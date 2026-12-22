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
#include "../app/sql_text.h"
#include <ctype.h>
#include <math.h>

#define CHAT_W     400
#define CHAT_TURNS 40        // domande e risposte tenute; oltre si scartano le più vecchie a coppie
#define CHAT_HEAD  38
#define CHAT_FOOT  56
#define CHAT_LABEL 18        // "Assistente" sopra la risposta

struct ChatPanel {
    bool      open;
    char*     turns[CHAT_TURNS];   // pari: domande, dispari: risposte
    bool      has_sql[CHAT_TURNS];
    int       h[CHAT_TURNS];       // altezza del testo a capo, per la larghezza hw
    int       hw, n, scroll, content_h, w;   // w: larghezza scelta trascinando il bordo sinistro
    bool      drag;
    LineEdit* input;
    struct ChatJob* job;           // risposta in arrivo: l'app resta usabile, Invia e Clear aspettano
    PlatformThread* th;
    uint64_t  typing_ms;
    Rect      r, list, btn_clear, btn_close, btn_ins[CHAT_TURNS];
};

typedef struct ChatJob { AssistConfig cfg; char url[512], model[128], key[512];   // copie: le Impostazioni restano modificabili
                         char* ctx; const char* const* turns; int n; char* out; char err[400]; atomic_int done; } ChatJob;

static void chat_job(void* a) {
    ChatJob* j = a;
    j->out = assistant_chat(&j->cfg, j->ctx, j->turns, j->n, j->err, sizeof(j->err));
    atomic_store(&j->done, 1);
}

// shortcut: chiudere l'app durante una risposta attende curl (fino al suo timeout), poi si libera tutto
static void chat_join(ChatPanel* c) {
    if (!c->job) return;
    if (c->th) platform_thread_join(c->th);
    free(c->job->ctx);
    c->th = NULL;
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

static void chat_send(AppWindow* app);

void chat_ask(AppWindow* app, const char* question) {
    if (!app->chat || !app->chat->open) chat_toggle(app);
    ChatPanel* c = app->chat;
    if (!c || !c->open || c->job) return;        // senza modello si apre la configurazione; con una risposta in corso si aspetta
    line_edit_set_text(c->input, question);
    chat_send(app);
}

void chat_free(AppWindow* app) {
    ChatPanel* c = app->chat;
    if (!c) return;
    chat_join(c);
    if (c->job) { free(c->job->out); free(c->job); }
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
    if (c->job || chat_need_model(app) || busy_guard(app)) return;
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
    ChatJob* j = calloc(1, sizeof(*j));
    char* ctx = q && j ? chat_context(app) : NULL;
    if (!ctx) { free(q); free(j); return; }
    c->turns[c->n] = q;
    c->has_sql[c->n] = false;
    c->h[c->n] = -1;
    c->n++;                                      // la domanda si vede subito, sotto i puntini dell'assistente
    *j = (ChatJob){ .ctx = ctx, .turns = (const char* const*)c->turns, .n = c->n };
    snprintf(j->url, sizeof(j->url), "%s", g_settings.assist_url);
    snprintf(j->model, sizeof(j->model), "%s", g_settings.assist_model);
    snprintf(j->key, sizeof(j->key), "%s", ap == AP_CLAUDE_LOGIN ? "" : g_settings.assist_key);
    j->cfg = (AssistConfig){ .provider = ap == AP_LOCAL ? ASSIST_OPENAI : ASSIST_CLAUDE, .url = j->url, .model = j->model, .key = j->key };
    c->th = platform_thread_start(chat_job, j);  // fino a 5 minuti: l'interfaccia resta libera
    c->job = j;
    if (!c->th) chat_job(j);
    line_edit_set_text(in, "");
    c->scroll = 1 << 28;
}

// risposta arrivata (chat_tick): nella conversazione, o la domanda torna nella riga per riprovare
static void chat_done(AppWindow* app) {
    ChatPanel* c = app->chat;
    ChatJob* j = c->job;
    chat_join(c);
    c->job = NULL;
    if (!j->out) {
        c->n--;
        line_edit_set_text(c->input, c->turns[c->n]);
        free(c->turns[c->n]);
        set_status(app, STATUS_ERROR, j->err[0] ? j->err : "The assistant did not answer", "");
        c->input->error = true;
    } else {
        char* sql = assistant_sql_block(j->out);
        c->has_sql[c->n] = sql != NULL;
        free(sql);
        c->turns[c->n] = j->out;
        c->h[c->n] = -1;
        c->n++;
        c->scroll = 1 << 28;                     // in fondo: draw_chat lo riporta nei limiti
        set_status(app, STATUS_OK, "The assistant answered", "");
    }
    free(j);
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
            if (abs(evt->mouse_x - c->r.x) <= 4 && evt->mouse_y >= c->r.y && evt->mouse_y < c->r.y + c->r.h) { c->drag = true; return true; }
            if (!inside) { line_edit_focus(c->input, false); return false; }
            if (rect_has(c->btn_close, evt->mouse_x, evt->mouse_y)) { chat_toggle(app); return true; }
            if (rect_has(c->btn_clear, evt->mouse_x, evt->mouse_y)) { if (!c->job) chat_clear(c); return true; }
            for (int i = 1; i < c->n; i += 2)
                if (c->has_sql[i] && rect_has(c->btn_ins[i], evt->mouse_x, evt->mouse_y)) { chat_insert(app, i); return true; }
            line_edit_focus(c->input, widget_contains_point((Widget*)c->input, evt->mouse_x, evt->mouse_y));
            widget_handle_event((Widget*)c->input, evt);
            return true;
        case EVT_MOUSE_UP: case EVT_MOUSE_MOVE:
            if (c->drag) {
                if (evt->type == EVT_MOUSE_UP) c->drag = false;
                else c->w = app->win_w - evt->mouse_x;
                platform_set_cursor(app->win, CURSOR_RESIZE_H);
                return true;
            }
            if (evt->type == EVT_MOUSE_MOVE && abs(evt->mouse_x - c->r.x) <= 4 && inside) { platform_set_cursor(app->win, CURSOR_RESIZE_H); return true; }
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
    ChatPanel* c = app->chat;
    if (c && c->job && atomic_load(&c->job->done)) { chat_done(app); return true; }
    if (!chat_visible(app)) return false;
    bool r = line_edit_tick(c->input, now_ms);
    if (c->job && now_ms - c->typing_ms >= 30) { c->typing_ms = now_ms; r = true; }   // puntini animati
    return r;
}

// blocchi di codice sempre scuri, anche col tema chiaro
static const Color CODE_BG = { 0x1b, 0x1e, 0x26, 0xff }, CODE_EDGE = { 0x2e, 0x33, 0x40, 0xff }, CODE_FG = { 0xd6, 0xdb, 0xe5, 0xff },
                   CODE_KW = { 0xc6, 0x92, 0xf0, 0xff }, CODE_TYPE = { 0x6c, 0xc4, 0xe0, 0xff }, CODE_FN = { 0x82, 0xaa, 0xff, 0xff },
                   CODE_STR = { 0xa8, 0xd6, 0x7e, 0xff }, CODE_NUM = { 0xf7, 0x9b, 0x6a, 0xff }, CODE_CMT = { 0x6b, 0x73, 0x86, 0xff };

// una riga SQL a colori, tagliata a xmax
static void code_line(PlatformWindow* win, const char* s, int n, int x, int y, int xmax, int px) {
    for (int i = 0, j; i < n && x < xmax; i = j) {
        Color col = CODE_FG; FontStyle fs = FONT_MONO;
        unsigned char ch = (unsigned char)s[i];
        j = i + 1;
        if (ch == '-' && j < n && s[j] == '-') { j = n; col = CODE_CMT; }
        else if (ch == '\'' || ch == '"') { while (j < n && s[j] != (char)ch) j++; j += j < n; col = CODE_STR; }
        else if (isdigit(ch)) { while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '.')) j++; col = CODE_NUM; }
        else if (isalpha(ch) || ch == '_') {
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            SqlWordKind k = sql_classify_word(s + i, j - i);
            if (k == SQL_WORD_KEYWORD) { col = CODE_KW; fs = FONT_MONO_BOLD; }
            else if (k == SQL_WORD_TYPE) col = CODE_TYPE;
            else if (k == SQL_WORD_FUNC || (j < n && s[j] == '(')) col = CODE_FN;
            else if (k == SQL_WORD_LITERAL) col = CODE_NUM;
        } else while (j < n && (s[j] & 0xc0) == 0x80) j++;     // resto del carattere UTF-8
        x += platform_draw_text_ex(win, s + i, j - i, (Point){ x, y }, col, px, fs);
    }
}

// quanti byte di una riga di codice entrano in maxc colonne, senza spezzare un carattere UTF-8
static int code_chunk(const char* p, int m, int maxc) {
    if (m <= maxc) return m;
    int k = maxc;
    while (k > 1 && (p[k] & 0xc0) == 0x80) k--;
    return k;
}

// markdown minimo delle risposte: ```blocchi``` scuri, # titoli, - elenchi, ** e ` tolti; draw=false misura soltanto
static int chat_md(PlatformWindow* win, const char* t, int x, int y, int w, Color fg, bool draw) {
    int y0 = y, px = TH_FONT_UI - 1, ch = platform_text_height(win, px, FONT_MONO) + 3;
    Color none = { 0, 0, 0, 0 }, c = draw ? fg : none;
    while (*t) {
        size_t n = strcspn(t, "\n");
        const char* p = t[n] ? t + n + 1 : t + n;
        if (!strncmp(t, "```", 3)) {
            int lines = 0, lab = n > 3 ? 16 : 0, cw = platform_measure_text_ex(win, "M", 1, px, FONT_MONO);
            int maxc = (w - 20) / (cw > 0 ? cw : 7);
            if (maxc < 8) maxc = 8;
            for (const char* q = p; *q && strncmp(q, "```", 3); q += *q == '\n') {
                int m = (int)strcspn(q, "\n"), o = 0;
                do { o += code_chunk(q + o, m - o, maxc); lines++; } while (o < m);
                q += m;
            }
            int bh = lines * ch + 16 + lab;
            if (draw) {
                ui_round_box(win, (Rect){ x, y, w, bh }, CODE_BG, CODE_EDGE, 6);
                if (lab) platform_draw_text_ex(win, t + 3, (int)n - 3, (Point){ x + 10, y + 5 }, CODE_CMT, TH_FONT_SMALL, FONT_MONO);
            }
            for (int ly = y + 8 + lab; *p && strncmp(p, "```", 3);) {
                int m = (int)strcspn(p, "\n"), o = 0;
                do {                                           // le righe lunghe vanno a capo (shortcut: anche dentro una parola)
                    int k = code_chunk(p + o, m - o, maxc);
                    if (draw) code_line(win, p + o, k, x + 10, ly, x + w - 10, px);
                    o += k; ly += ch;
                } while (o < m);
                p += m + (p[m] == '\n');
            }
            if (*p) { p += strcspn(p, "\n"); p += *p == '\n'; }
            y += bh + 6; t = p;
            continue;
        }
        char line[1600];
        const char* q = t;
        int h = 0, ind = 0, k = 0;
        bool head = *q == '#';
        while (*q == '#') q++;
        while (*q == ' ' && q < t + n) q++;
        if (!head && (q[0] == '-' || q[0] == '*') && q[1] == ' ') { q += 2; ind = 16; }
        for (; q < t + n && k < (int)sizeof(line) - 1; q++)
            if (*q != '`' && !(q[0] == '*' && q[1] == '*' && q++)) line[k++] = *q;
        line[k] = 0;
        if (!k) h = 6;
        else if (head) {
            if (draw) platform_draw_text_ex(win, line, k, (Point){ x, y + 2 }, fg, TH_FONT_UI, FONT_UI_BOLD);
            h = platform_text_height(win, TH_FONT_UI, FONT_UI_BOLD) + 6;
        } else {
            if (ind && draw) platform_draw_text_ex(win, "\xe2\x80\xa2", -1, (Point){ x + 3, y }, fg, TH_FONT_UI, FONT_UI);
            h = ui_text_wrap(win, line, x + ind, y, w - ind, c, TH_FONT_UI) + 2;
        }
        y += h; t = p;
    }
    return y - y0;
}

static void chat_layout(AppWindow* app) {
    ChatPanel* c = app->chat;
    int mx = app->win_w * 70 / 100, w = c->w ? c->w : CHAT_W;
    if (w > mx) w = mx;
    if (w < 280) w = 280 < app->win_w / 2 ? 280 : app->win_w / 2;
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

    // domande: bolla a destra larga quanto il testo; risposte: testo libero a tutta larghezza
    int ta = c->list.w - 28, mw = c->list.w * 82 / 100, tu = mw - 24;
    if (c->hw != c->list.w) { c->hw = c->list.w; for (int i = 0; i < c->n; i++) c->h[i] = -1; }
    c->content_h = 12;
    for (int i = 0; i < c->n; i++) {                           // shortcut: altezze rifatte solo al cambio di larghezza
        if (c->h[i] < 0) c->h[i] = chat_md(win, c->turns[i], 0, 0, i & 1 ? ta : tu, TH_TEXT, false);
        c->content_h += i & 1 ? CHAT_LABEL + c->h[i] + (c->has_sql[i] ? 34 : 0) + 16 : c->h[i] + 16 + 12;
    }
    if (c->job) c->content_h += CHAT_LABEL + 24;
    int max_scroll = c->content_h - c->list.h > 0 ? c->content_h - c->list.h : 0;
    if (c->scroll > max_scroll) c->scroll = max_scroll;
    if (c->scroll < 0) c->scroll = 0;
    platform_set_clip(win, c->list);
    if (!c->n)
        ui_text_wrap(win, tr("Ask about the query in the editor, the tables in the designer, the Learn exercise or the "
                             "server. The assistant sees what is open in the window."),
                     c->list.x + 16, c->list.y + 16, c->list.w - 32, TH_TEXT_DIM, TH_FONT_UI);
    int y = c->list.y + 12 - c->scroll, x = c->list.x + 14;
    for (int i = 0; i < c->n; i++) {
        bool q = !(i & 1);
        int bh = q ? c->h[i] + 16 : CHAT_LABEL + c->h[i] + (c->has_sql[i] ? 34 : 0);
        c->btn_ins[i] = (Rect){ 0, 0, 0, 0 };
        if (y + bh >= c->list.y && y <= c->list.y + c->list.h) {
            if (q) {
                int bw = mw;
                if (!strchr(c->turns[i], '\n')) {
                    int tw = platform_measure_text_ex(win, c->turns[i], (int)strlen(c->turns[i]), TH_FONT_UI, FONT_UI) + 24;
                    if (tw < bw) bw = tw;
                }
                Rect b = { c->list.x + c->list.w - 14 - bw, y, bw, bh };
                ui_round_box(win, b, TH_ACCENT_SOFT, TH_ACCENT_SOFT, 12);
                chat_md(win, c->turns[i], b.x + 12, b.y + 8, tu, TH_ACCENT_TEXT, true);
            } else {
                platform_draw_text_ex(win, tr("Assistant"), -1, (Point){ x, y }, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
                chat_md(win, c->turns[i], x, y + CHAT_LABEL, ta, TH_TEXT, true);
                if (c->has_sql[i]) {
                    c->btn_ins[i] = (Rect){ x, y + bh - 28, 150, 24 };
                    draw_bar_button(app, c->btn_ins[i], "Insert into editor", false);
                }
            }
        }
        y += bh + (q ? 12 : 16);
    }
    if (c->job) {                                              // l'assistente sta scrivendo: tre puntini che ondeggiano
        platform_draw_text_ex(win, tr("Assistant"), -1, (Point){ x, y }, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        float t = (float)(platform_time_ms() % 1200) / 1200.0f * 6.2831853f;
        for (int k = 0; k < 3; k++) {
            float v = (sinf(t - k * 0.9f) + 1) / 2;            // 0..1: altezza e colore di ciascun puntino
            Color d = TH_TEXT_DIM, a = TH_ACCENT, col = { (uint8_t)(d.r + (a.r - d.r) * v), (uint8_t)(d.g + (a.g - d.g) * v),
                                                          (uint8_t)(d.b + (a.b - d.b) * v), 0xff };
            platform_fill_rect_rounded(win, (Rect){ x + 2 + k * 13, y + CHAT_LABEL + 6 - (int)(v * 4), 7, 7 }, col, 3);
        }
    }
    platform_reset_clip(win);
    platform_fill_rect(win, (Rect){ c->r.x, c->list.y + c->list.h, c->r.w, 1 }, TH_BORDER);
    widget_draw((Widget*)c->input, win);
    platform_draw_text_ex(win, tr("Enter to send"), -1, (Point){ c->r.x + 12, c->r.y + c->r.h - 14 },
                          TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
}
