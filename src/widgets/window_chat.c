/*
SCOPO: AS2, chat laterale dell'assistente: conversazione a più turni in un pannello a destra (Ctrl+Shift+A),
       con il contesto della finestra (editor, designer, Learn, server) mandato a ogni domanda.
*/
#include "../app/i18n.h"
#include "window_int.h"
#include "../app/table_design.h"
#include "../app/assistant.h"
#include "schema_view.h"
#include "learn_view.h"

#define CHAT_W     400
#define CHAT_TURNS 40        // domande e risposte tenute; oltre si scartano le più vecchie a coppie
#define CHAT_HEAD  38
#define CHAT_FOOT  56

struct ChatPanel {
    bool      open;
    char*     turns[CHAT_TURNS];   // pari: domande, dispari: risposte
    bool      has_sql[CHAT_TURNS];
    int       h[CHAT_TURNS];       // altezza del testo a capo, per la larghezza hw
    int       hw, n, scroll, content_h;
    LineEdit* input;
    Rect      r, list, btn_clear, btn_close, btn_ins[CHAT_TURNS];
};

typedef struct { AssistConfig cfg; const char* ctx; const char* const* turns; int n; char* out; char err[400]; } ChatJob;

static void chat_job(void* a) {
    ChatJob* j = a;
    j->out = assistant_chat(&j->cfg, j->ctx, j->turns, j->n, j->err, sizeof(j->err));
}

static bool chat_visible(const AppWindow* app) {
    return app->chat && app->chat->open && app->mode == APP_MODE_EDITOR;
}

// AS1: nessun modello prestabilito: prima si collega in Settings > Assistant
static bool chat_need_model(AppWindow* app) {
    if (g_settings.assist_provider != AP_NONE) return false;
    settings_open_panel(app);
    app->settings_section = 6;
    set_status(app, STATUS_ERROR, "Connect a model first: Settings > Assistant", "");
    return true;
}

void chat_toggle(AppWindow* app) {
    if (!app->chat) {
        if (!(app->chat = calloc(1, sizeof(*app->chat)))) return;
        app->chat->input = line_edit_create(tr("Ask anything about the editor, designer, Learn or server"));
        app->chat->input->base.user_data = app;
        app->chat->input->win = app->win;
    }
    ChatPanel* c = app->chat;
    if (!c->open && chat_need_model(app)) return;
    c->open = !c->open;
    line_edit_focus(c->input, c->open);
}

void chat_free(AppWindow* app) {
    ChatPanel* c = app->chat;
    if (!c) return;
    for (int i = 0; i < c->n; i++) free(c->turns[i]);
    widget_destroy((Widget*)c->input);
    free(c);
    app->chat = NULL;
}

static void chat_clear(ChatPanel* c) {
    for (int i = 0; i < c->n; i++) free(c->turns[i]);
    c->n = c->scroll = 0;
}

// contesto della finestra; mai token, password o indirizzi di amministrazione del server
static char* chat_context(AppWindow* app) {
    size_t cap = ASSIST_CONTEXT_MAX, len = 0;
    char* s = malloc(cap);
    if (!s) return NULL;
    s[0] = '\0';
#define CTX(...) do { if (len < cap) { int k_ = snprintf(s + len, cap - len, __VA_ARGS__); \
                      if (k_ > 0) len += (size_t)k_ < cap - len ? (size_t)k_ : cap - len - 1; } } while (0)
    static const char* pages[PAGE_COUNT] = { "SQL editor", "Designer", "Learn" };
    CTX("Open page: %s\n", pages[app->page >= 0 && app->page < PAGE_COUNT ? app->page : 0]);
    char db[64] = "";
    const char* sdb = app->schema ? schema_view_db(app->schema) : NULL;
    if (app->page == PAGE_DESIGNER && sdb && sdb[0]) snprintf(db, sizeof(db), "%.63s", sdb);
    else design_db(app, db, sizeof(db));
    CTX("Current database: %s\n", db[0] ? db : "(none)");
    CTX("\nQuery in the editor:\n%.40000s\n", textbox_get_text(app->editor));
    char* sel = textbox_get_selection(app->editor);
    if (sel) CTX("\nSelected text in the editor:\n%.8000s\n", sel);
    free(sel);
    const char* st = app->schema ? schema_view_table(app->schema) : NULL;
    if (app->page == PAGE_DESIGNER && st && st[0]) CTX("\nTable selected in the designer: %s\n", st);
    char* schema = db[0] ? design_schema_sql(db, 100u << 10) : NULL;
    if (schema) CTX("\nSchema of %s:\n%s\n", db, schema);
    free(schema);
    if (app->learn && len + 1 < cap) {
        CTX("\nLearn page:\n");
        learn_view_context(app->learn, s + len, cap - len);
        len += strlen(s + len);
    }
    if (app->server && len + 1 < cap) {
        CTX("\n");
        server_panel_context(app->server, s + len, cap - len);
    }
#undef CTX
    return s;
}

static void chat_send(AppWindow* app) {
    ChatPanel* c = app->chat;
    LineEdit* in = c->input;
    if (!in->text[0]) { in->error = true; return; }
    if (chat_need_model(app) || busy_guard(app)) return;
    int ap = g_settings.assist_provider;        // AS1: AP_CLAUDE_LOGIN usa il token di ant auth login
    if (ap == AP_CLAUDE_KEY && !g_settings.assist_key[0]) {
        set_status(app, STATUS_ERROR, "Write the API key in Settings > Assistant", "");
        return;
    }
    if (c->n + 2 > CHAT_TURNS) {                 // si scarta la coppia più vecchia
        free(c->turns[0]); free(c->turns[1]);
        memmove(c->turns, c->turns + 2, (size_t)(c->n - 2) * sizeof(c->turns[0]));
        memmove(c->has_sql, c->has_sql + 2, (size_t)(c->n - 2) * sizeof(c->has_sql[0]));
        memmove(c->h, c->h + 2, (size_t)(c->n - 2) * sizeof(c->h[0]));
        c->n -= 2;
    }
    char* q = strdup(in->text);
    char* ctx = chat_context(app);
    if (!q || !ctx) { free(q); free(ctx); return; }
    c->turns[c->n] = q;
    c->has_sql[c->n] = false;
    c->h[c->n] = -1;
    ChatJob j = { .cfg = { ap == AP_LOCAL ? ASSIST_OPENAI : ASSIST_CLAUDE, g_settings.assist_url,
                           g_settings.assist_model, ap == AP_CLAUDE_LOGIN ? "" : g_settings.assist_key },
                  .ctx = ctx, .turns = (const char* const*)c->turns, .n = c->n + 1 };
    ui_call(chat_job, &j);                       // fino a 5 minuti: fuori dal thread dell'interfaccia
    free(ctx);
    if (!j.out) {                                // la domanda resta nella riga per riprovare
        free(q);
        set_status(app, STATUS_ERROR, j.err[0] ? j.err : "The assistant did not answer", "");
        in->error = true;
        return;
    }
    char* sql = assistant_sql_block(j.out);
    c->has_sql[c->n + 1] = sql != NULL;
    free(sql);
    c->turns[c->n + 1] = j.out;
    c->h[c->n + 1] = -1;
    c->n += 2;
    c->scroll = 1 << 28;                         // in fondo: draw_chat lo riporta nei limiti
    line_edit_set_text(in, "");
    set_status(app, STATUS_OK, "The assistant answered", "");
}

static void chat_insert(AppWindow* app, int i) {   // l'SQL va nell'editor da rivedere, mai eseguito
    char* sql = assistant_sql_block(app->chat->turns[i]);
    if (!sql) return;
    size_t n = strlen(sql);
    while (n && (sql[n - 1] == '\n' || sql[n - 1] == ' ')) sql[--n] = '\0';
    set_page(app, PAGE_SQL);
    editor_append(app, sql);
    free(sql);
    set_status(app, STATUS_OK, "Assistant's answer inserted into the editor: review it, then run it", "");
}

bool chat_event(AppWindow* app, sEvent* evt) {
    if (!chat_visible(app)) return false;
    ChatPanel* c = app->chat;
    bool inside = rect_has(c->r, evt->mouse_x, evt->mouse_y);
    switch (evt->type) {
        case EVT_MOUSE_DOWN:
            if (!inside) { line_edit_focus(c->input, false); return false; }
            if (rect_has(c->btn_close, evt->mouse_x, evt->mouse_y)) { chat_toggle(app); return true; }
            if (rect_has(c->btn_clear, evt->mouse_x, evt->mouse_y)) { chat_clear(c); return true; }
            for (int i = 1; i < c->n; i += 2)
                if (c->has_sql[i] && rect_has(c->btn_ins[i], evt->mouse_x, evt->mouse_y)) { chat_insert(app, i); return true; }
            line_edit_focus(c->input, widget_contains_point((Widget*)c->input, evt->mouse_x, evt->mouse_y));
            widget_handle_event((Widget*)c->input, evt);
            return true;
        case EVT_MOUSE_UP: case EVT_MOUSE_MOVE:
            if (line_edit_focused(c->input)) widget_handle_event((Widget*)c->input, evt);
            return inside;
        case EVT_MOUSE_WHEEL:
            if (!inside) return false;
            c->scroll -= evt->wheel_delta * 40;
            return true;
        case EVT_KEY_DOWN:
        case EVT_CHAR:
            if (!line_edit_focused(c->input)) return false;
            if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ENTER) { chat_send(app); return true; }
            if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) { line_edit_focus(c->input, false); return true; }
            if (evt->modifiers & SV_MOD_CTRL && evt->modifiers & SV_MOD_SHIFT) return false;   // Ctrl+Shift+A chiude
            c->input->error = false;
            widget_handle_event((Widget*)c->input, evt);
            return true;
        default:
            return false;
    }
}

bool chat_tick(AppWindow* app, uint64_t now_ms) {
    return chat_visible(app) && line_edit_tick(app->chat->input, now_ms);
}

static void chat_layout(AppWindow* app) {
    ChatPanel* c = app->chat;
    int w = app->win_w * 45 / 100 < CHAT_W ? app->win_w * 45 / 100 : CHAT_W;
    c->r = (Rect){ app->win_w - w, TOP_H, w, app->win_h - TOP_H - app->footer_h };
    c->btn_close = (Rect){ c->r.x + w - 32, c->r.y + 7, 24, 24 };
    c->btn_clear = (Rect){ c->btn_close.x - 70, c->r.y + 7, 64, 24 };
    c->list = (Rect){ c->r.x + 1, c->r.y + CHAT_HEAD, w - 1, c->r.h - CHAT_HEAD - CHAT_FOOT };
    c->input->base.bounds = (Rect){ c->r.x + 10, c->r.y + c->r.h - CHAT_FOOT + 6, w - 20, 26 };
}

void draw_chat(AppWindow* app) {
    if (!chat_visible(app)) return;
    ChatPanel* c = app->chat;
    PlatformWindow* win = app->win;
    chat_layout(app);
    platform_fill_rect(win, c->r, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){ c->r.x, c->r.y, 1, c->r.h }, TH_BORDER_STRONG);
    platform_draw_text_ex(win, tr("Assistant chat"), -1, (Point){ c->r.x + 12, ui_text_y(win, (Rect){ 0, c->r.y, 0, CHAT_HEAD }, TH_FONT_UI, FONT_UI_BOLD) },
                          TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
    draw_bar_button(app, c->btn_clear, "Clear", false);
    if (rect_has(c->btn_close, app->mouse_x, app->mouse_y)) ui_round_box(win, c->btn_close, TH_ELEVATED_HOVER, TH_ELEVATED_HOVER, 4);
    ui_icon_cross(win, c->btn_close.x + 12, c->btn_close.y + 12, 8, TH_TEXT_MUTED);
    platform_fill_rect(win, (Rect){ c->r.x, c->list.y - 1, c->r.w, 1 }, TH_BORDER);

    int tw = c->list.w - 44;                                   // testo dentro la bolla
    if (c->hw != tw) { c->hw = tw; for (int i = 0; i < c->n; i++) c->h[i] = -1; }
    c->content_h = 10;
    for (int i = 0; i < c->n; i++) {                           // shortcut: altezze rifatte solo al cambio di larghezza
        if (c->h[i] < 0) c->h[i] = ui_text_wrap(win, c->turns[i], 0, 0, tw, (Color){ 0, 0, 0, 0 }, TH_FONT_UI);
        c->content_h += c->h[i] + 20 + (c->has_sql[i] ? 32 : 0) + 10;
    }
    int max_scroll = c->content_h - c->list.h > 0 ? c->content_h - c->list.h : 0;
    if (c->scroll > max_scroll) c->scroll = max_scroll;
    if (c->scroll < 0) c->scroll = 0;
    platform_set_clip(win, c->list);
    if (!c->n)
        ui_text_wrap(win, tr("Ask about the query in the editor, the tables in the designer, the Learn exercise or the "
                             "server. The assistant sees what is open in the window."),
                     c->list.x + 16, c->list.y + 16, c->list.w - 32, TH_TEXT_DIM, TH_FONT_UI);
    int y = c->list.y + 10 - c->scroll;
    for (int i = 0; i < c->n; i++) {
        int bh = c->h[i] + 20 + (c->has_sql[i] ? 32 : 0);
        bool q = !(i & 1);
        Rect b = { q ? c->list.x + 30 : c->list.x + 10, y, c->list.w - 40, bh };
        c->btn_ins[i] = (Rect){ 0, 0, 0, 0 };
        if (y + bh >= c->list.y && y <= c->list.y + c->list.h) {
            ui_round_box(win, b, q ? TH_ACCENT_SOFT : TH_ELEVATED, q ? TH_ACCENT : TH_BORDER, 6);
            ui_text_wrap(win, c->turns[i], b.x + 12, b.y + 10, tw, q ? TH_ACCENT_TEXT : TH_TEXT, TH_FONT_UI);
            if (c->has_sql[i]) {
                c->btn_ins[i] = (Rect){ b.x + 10, b.y + bh - 32, 150, 24 };
                draw_bar_button(app, c->btn_ins[i], "Insert into editor", false);
            }
        }
        y += bh + 10;
    }
    platform_reset_clip(win);
    platform_fill_rect(win, (Rect){ c->r.x, c->list.y + c->list.h, c->r.w, 1 }, TH_BORDER);
    widget_draw((Widget*)c->input, win);
    platform_draw_text_ex(win, tr("Enter to send"), -1, (Point){ c->r.x + 12, c->r.y + c->r.h - 14 },
                          TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
}
