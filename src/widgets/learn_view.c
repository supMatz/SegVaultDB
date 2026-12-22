// pagina Learn: vedi learn_view.h
#include "learn_view.h"
#include "theme.h"
#include "table_view.h"
#include "../app/i18n.h"
#include "../app/db_tools.h"
#include "../bridge/db_api.h"
#include "../../include/common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LV_LIST_W 260
#define LV_ROW_H  30
#define LV_PAD    16

struct LearnView {
    PlatformWindow* win;
    char*        script;             // copia dello script dell'editor
    DbtExercise* ex;
    int          n, sel, list_scroll;
    signed char* verdict;            // -1 = non ancora corretto, altrimenti DbtVerdict
    unsigned char* tries;            // tentativi sbagliati per esercizio: il -- @hint dal secondo
    unsigned long long course;       // dbt_course_key del corso caricato (0 = nessuno)
    char         data_dir[512];      // dove sta learn_<corso>.txt; vuota = esiti solo in memoria
    char         db[128], err[256];
    size_t       span_off, span_len; // la risposta scelta nello script
    TextBox*     box;
    LearnAction  pending;            // Ctrl+Enter nella casella
    TableView   *mine_tv, *exp_tv;
    QueryResult *mine, *expected, *diff;   // diff = righe mancanti e in più, al posto dell'atteso
    char         msg[1024];          // il dettaglio (fino a 512) e poi l'eventuale suggerimento
    int          msg_kind;           // 0 niente, 1 giusto, 2 sbagliato o errore, 3 informazione
    bool         plan;               // la tabella di sinistra mostra il piano passo per passo
    bool         ran;                // Verifica o Spiega già premuti su questo esercizio
    Rect         list_r, box_r, btn[3], mine_r, exp_r;
    int          mx, my;
};

static bool in_rect(Rect r, int x, int y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void on_box_execute(const char* text, void* ud) { (void)text; ((LearnView*)ud)->pending = LV_CHECK; }

static void free_results(LearnView* v) {
    table_view_clear(v->mine_tv);
    table_view_clear(v->exp_tv);
    db_result_free(v->mine);
    db_result_free(v->expected);
    db_result_free(v->diff);
    v->mine = v->expected = v->diff = NULL;
    v->ran = false;
}

LearnView* learn_view_create(PlatformWindow* win) {
    LearnView* v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->win = win;
    v->box = textbox_create(0, 0, 0, 0);
    v->mine_tv = table_view_create(0, 0, 0, 0);
    v->exp_tv = table_view_create(0, 0, 0, 0);
    if (!v->box || !v->mine_tv || !v->exp_tv) { learn_view_destroy(v); return NULL; }
    v->box->win = win;
    v->box->base.user_data = v;
    v->box->on_execute = on_box_execute;
    return v;
}

void learn_view_destroy(LearnView* v) {
    if (!v) return;
    free_results(v);
    if (v->box) widget_destroy((Widget*)v->box);
    if (v->mine_tv) widget_destroy((Widget*)v->mine_tv);
    if (v->exp_tv) widget_destroy((Widget*)v->exp_tv);
    dbt_exercises_free(v->ex, v->n);
    free(v->verdict);
    free(v->tries);
    free(v->script);
    free(v);
}

const char* learn_view_script(LearnView* v) { return v && v->script ? v->script : ""; }
const char* learn_view_answer(LearnView* v) { return v ? textbox_get_text(v->box) : ""; }
size_t learn_view_answer_offset(LearnView* v) { return v ? v->span_off : 0; }
TextBox* learn_view_box(LearnView* v) { return v ? v->box : NULL; }
void learn_view_focus(LearnView* v, bool focused) { if (v) textbox_focus(v->box, focused); }

void learn_view_apply_theme(LearnView* v) {
    if (!v) return;
    table_view_apply_theme(v->mine_tv);
    table_view_apply_theme(v->exp_tv);
}

bool learn_view_tick(LearnView* v, uint64_t now_ms) {
    return v && v->box->base.state == WIDGET_STATE_FOCUSED && textbox_tick(v->box, now_ms);
}

// file dell'avanzamento del corso caricato: false se manca la cartella dei dati
static bool progress_path(const LearnView* v, char* out, size_t n) {
    return v->data_dir[0] && v->n > 0 && (size_t)snprintf(out, n, "%s/learn_%016llx.txt", v->data_dir, v->course) < n;
}
static void load_progress(LearnView* v) { char p[600]; if (progress_path(v, p, sizeof(p))) dbt_progress_load(p, v->ex, v->verdict, v->n); }
static void save_progress(const LearnView* v) { char p[600]; if (progress_path(v, p, sizeof(p))) dbt_progress_save(p, v->ex, v->verdict, v->n); }

void learn_view_set_data_dir(LearnView* v, const char* dir) {
    if (!v) return;
    snprintf(v->data_dir, sizeof(v->data_dir), "%s", dir ? dir : "");
    load_progress(v);
}

// prende lo script s (malloc) e i suoi esercizi. keep_off = offset della risposta da tenere scelta
// (l'esercizio che la contiene), o (size_t)-1 = tiene quello con lo stesso titolo
static void install(LearnView* v, char* s, size_t keep_off) {
    int n = 0;
    char db[128] = "", err[256] = "";
    DbtExercise* ex = dbt_exercises_parse(s, &n, db, sizeof(db), err, sizeof(err));
    if (!ex) n = 0;
    signed char* verdict = n > 0 ? malloc((size_t)n) : NULL;
    unsigned char* tries = n > 0 ? calloc((size_t)n, 1) : NULL;   // shortcut: solo in memoria, salvarli se servisse
    if (n > 0 && (!verdict || !tries)) {
        free(verdict); free(tries); verdict = NULL; tries = NULL;
        dbt_exercises_free(ex, n); ex = NULL; n = 0; snprintf(err, sizeof(err), "Out of memory");
    }
    const char* old_title = v->sel < v->n ? v->ex[v->sel].title : "";
    int sel = -1;
    for (int i = 0; i < n; i++) {
        verdict[i] = -1;
        for (int j = 0; j < v->n; j++)
            if (!strcmp(ex[i].title, v->ex[j].title)) { verdict[i] = v->verdict[j]; tries[i] = v->tries[j]; break; }
        if (keep_off != (size_t)-1 ? (size_t)(ex[i].head - s) <= keep_off : sel < 0 && !strcmp(ex[i].title, old_title))
            sel = i;
    }
    if (sel < 0) sel = n > 0 ? SV_MIN(v->sel, n - 1) : 0;
    bool same = sel < n && !strcmp(ex[sel].title, old_title);
    dbt_exercises_free(v->ex, v->n);
    free(v->verdict);
    free(v->tries);
    free(v->script);
    v->ex = ex;
    v->n = n;
    v->verdict = verdict;
    v->tries = tries;
    v->script = s;
    v->sel = sel;
    snprintf(v->db, sizeof(v->db), "%s", db);
    snprintf(v->err, sizeof(v->err), "%s", err);
    unsigned long long key = n > 0 ? dbt_course_key(ex, n) : 0;
    if (key != v->course) { v->course = key; load_progress(v); }   // solo a corso cambiato: non a ogni tasto
    if (!same) { free_results(v); v->msg_kind = 0; v->msg[0] = 0; }
}

// porta nella casella la risposta dell'esercizio scelto; force = è un altro esercizio (dimentica annulla/ripeti)
static void show_answer(LearnView* v, bool force) {
    if (v->sel >= v->n) { v->span_off = v->span_len = 0; return; }
    DbtExercise* x = &v->ex[v->sel];
    v->span_off = x->ans_off;
    v->span_len = x->ans_len;
    char* a = malloc(x->ans_len + 1);
    if (!a) return;
    memcpy(a, v->script + x->ans_off, x->ans_len);
    a[x->ans_len] = 0;
    if (force || strcmp(a, textbox_get_text(v->box))) {
        textbox_set_text(v->box, a);
        textbox_clear_history(v->box);
    }
    free(a);
}

void learn_view_load(LearnView* v, const char* script) {
    if (!v) return;
    char* s = strdup(script ? script : "");
    if (!s) return;
    install(v, s, (size_t)-1);
    show_answer(v, false);
}

// la casella è cambiata: la risposta nuova prende il posto della vecchia nello script
static void sync_edit(LearnView* v) {
    const char* a = textbox_get_text(v->box);
    size_t alen = strlen(a), slen = strlen(v->script);
    size_t off = SV_MIN(v->span_off, slen), end = SV_MIN(off + v->span_len, slen);
    bool nb = alen && off > 0 && v->script[off - 1] != '\n';               // titolo sull'ultima riga
    bool na = alen && v->script[end] != '\n' && v->script[end] != '\0';    // esercizio dopo senza riga vuota
    char* s = malloc(slen - (end - off) + alen + 3);
    if (!s) return;
    memcpy(s, v->script, off);
    size_t p = off;
    if (nb) s[p++] = '\n';
    memcpy(s + p, a, alen);
    p += alen;
    if (na) s[p++] = '\n';
    memcpy(s + p, v->script + end, slen - end + 1);
    off += nb;
    install(v, s, off);
    v->span_off = off;
    v->span_len = alen;
    if (v->sel < v->n) v->verdict[v->sel] = -1;
    v->msg_kind = 0;
    v->msg[0] = 0;
}

static void select_exercise(LearnView* v, int i) {
    if (i < 0 || i >= v->n || i == v->sel) return;
    v->sel = i;
    v->plan = false;
    free_results(v);
    v->msg_kind = 0;
    v->msg[0] = 0;
    show_answer(v, true);
}

static void button(LearnView* v, Rect r, const char* label, bool primary) {
    PlatformWindow* win = v->win;
    label = tr(label);
    bool hov = in_rect(r, v->mx, v->my);
    if (primary) platform_fill_rect_rounded(win, r, hov ? TH_ACCENT_HOVER : TH_ACCENT, 6);
    else ui_round_box(win, r, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER, 6);
    FontStyle fs = primary ? FONT_UI_BOLD : FONT_UI;
    int w = platform_measure_text_ex(win, label, -1, TH_FONT_UI, fs);
    platform_draw_text_ex(win, label, -1, (Point){ r.x + (r.w - w) / 2, ui_text_y(win, r, TH_FONT_UI, fs) },
                          primary ? TH_ON_ACCENT : TH_TEXT, TH_FONT_UI, fs);
}

// segno dell'esito: spunta, croce o cerchio vuoto (da fare, non corretta o dati diversi)
static void mark(PlatformWindow* win, int cx, int cy, int verdict) {
    if (verdict == DBT_CORRECT) ui_icon_check(win, cx, cy, 16, TH_SUCCESS);
    else if (verdict >= 0 && verdict != DBT_NOT_GRADED && verdict != DBT_DATA_DIFF) ui_icon_cross(win, cx, cy, 16, TH_ERROR);
    else { ui_circle(win, cx, cy, 6, TH_BORDER); ui_circle(win, cx, cy, 5, TH_SURFACE); }
}

static void draw_list(LearnView* v) {
    PlatformWindow* win = v->win;
    Rect L = v->list_r;
    platform_fill_rect(win, L, TH_SURFACE);
    platform_fill_rect(win, (Rect){ L.x + L.w - 1, L.y, 1, L.h }, TH_BORDER);
    int done = 0;
    for (int i = 0; i < v->n; i++) done += v->verdict[i] == DBT_CORRECT;
    platform_draw_text_ex(win, tr("Exercises"), -1, (Point){ L.x + LV_PAD, L.y + 14 }, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
    char line[192];
    snprintf(line, sizeof(line), tr("%d of %d correct"), done, v->n);
    platform_draw_text_ex(win, line, -1, (Point){ L.x + LV_PAD, L.y + 36 }, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
    int top = L.y + 60, vis = SV_MAX(1, (L.y + L.h - top) / LV_ROW_H);
    v->list_scroll = SV_CLAMP(v->list_scroll, 0, SV_MAX(0, v->n - vis));
    platform_set_clip(win, (Rect){ L.x, top, L.w - 1, SV_MAX(0, L.y + L.h - top) });
    for (int i = v->list_scroll; i < v->n && i - v->list_scroll <= vis; i++) {
        Rect row = { L.x, top + (i - v->list_scroll) * LV_ROW_H, L.w - 1, LV_ROW_H };
        if (i == v->sel) platform_fill_rect(win, row, TH_ACCENT_SOFT);
        else if (in_rect(row, v->mx, v->my)) platform_fill_rect(win, row, TH_ELEVATED_HOVER);
        mark(win, row.x + LV_PAD + 6, row.y + row.h / 2, v->verdict[i]);
        snprintf(line, sizeof(line), "%d. %s", i + 1, v->ex[i].title);
        ui_text_clipped(win, line, row.x + LV_PAD + 20, ui_text_y(win, row, TH_FONT_UI, FONT_UI), row.w - LV_PAD * 2 - 20,
                        i == v->sel ? TH_TEXT : TH_TEXT_DIM, TH_FONT_UI, FONT_UI);
    }
    platform_reset_clip(win);
}

static const char* const BTN_LABEL[] = { "Check", "Explain step by step", "Ask the assistant\xe2\x80\xa6" };

void learn_view_draw(LearnView* v, Rect r) {
    if (!v) return;
    PlatformWindow* win = v->win;
    platform_fill_rect(win, r, TH_BG);
    v->list_r = (Rect){ r.x, r.y, SV_MIN(LV_LIST_W, r.w / 3), r.h };
    draw_list(v);
    int x0 = v->list_r.x + v->list_r.w + LV_PAD, w = r.x + r.w - LV_PAD - x0, y = r.y + LV_PAD;
    v->box_r = v->mine_r = v->exp_r = (Rect){ 0 };
    for (int i = 0; i < 3; i++) v->btn[i] = (Rect){ 0 };
    // i widget non disegnati non devono prendere clic nella posizione vecchia
    v->box->base.bounds = v->mine_tv->base.bounds = v->exp_tv->base.bounds = (Rect){ 0 };
    if (w < 120) return;
    if (v->n == 0) {
        platform_draw_text_ex(win, tr("No exercises in the editor"), -1, (Point){ x0, y }, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
        y += 28;
        y += ui_text_wrap(win, v->err[0] ? tr(v->err) : tr("Open a course with File > Open or write one in the editor."),
                          x0, y, w, TH_TEXT_DIM, TH_FONT_UI) + 8;
        ui_text_wrap(win, tr("Each exercise starts with a line \"-- @exercise <task>\", then \"-- @expect <query>\" "
                             "with the query that gives the right result, then your answer. For changes (INSERT, UPDATE, DELETE, "
                             "CREATE...) add \"-- @check <SELECT>\": it reads the final state on a copy of the database."),
                     x0, y, w, TH_TEXT_DIM, TH_FONT_UI);
        return;
    }
    char line[96];
    snprintf(line, sizeof(line), tr("Exercise %d of %d"), v->sel + 1, v->n);
    platform_draw_text_ex(win, line, -1, (Point){ x0, y }, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
    y += 20;
    y += ui_text_wrap(win, v->ex[v->sel].title, x0, y, w, TH_TEXT, TH_FONT_UI) + 10;
    int bh = SV_CLAMP((r.y + r.h - y) / 3, 72, 240);
    v->box_r = (Rect){ x0, y, w, bh };
    bool foc = v->box->base.state == WIDGET_STATE_FOCUSED;
    ui_round_box(win, v->box_r, TH_EDITOR_BG, foc ? TH_ACCENT : TH_BORDER, 6);
    v->box->base.bounds = (Rect){ x0 + 3, y + 3, w - 6, bh - 6 };
    widget_draw((Widget*)v->box, win);
    y += bh + 10;
    int bx = x0;
    for (int i = 0; i < 3; i++) {
        int bwid = platform_measure_text_ex(win, tr(BTN_LABEL[i]), -1, TH_FONT_UI, FONT_UI_BOLD) + 28;
        v->btn[i] = (Rect){ bx, y, bwid, 32 };
        button(v, v->btn[i], BTN_LABEL[i], i == 0);
        bx += bwid + 8;
    }
    y += 32 + 10;
    if (v->msg_kind) {
        Color c = v->msg_kind == 1 ? TH_SUCCESS : v->msg_kind == 2 ? TH_ERROR : TH_TEXT_DIM;
        y += ui_text_wrap(win, v->msg, x0, y, w, c, TH_FONT_UI) + 8;
    }
    int th = r.y + r.h - LV_PAD - (y + 20), cw = v->plan ? w : (w - LV_PAD) / 2;
    if (th >= 48 && !v->ran) {
        ui_text_wrap(win, tr("Press Check (Ctrl+Enter) to run your answer and compare it with the expected result."),
                     x0, y, w, TH_TEXT_DIM, TH_FONT_UI);
    } else if (th >= 48) {
        const char* head[2] = { v->plan ? tr("Step by step") : tr("Your result"),
                               v->diff ? tr("Differences") : tr("Expected") };
        TableView* tv[2] = { v->mine_tv, v->exp_tv };
        Rect* tr_r[2] = { &v->mine_r, &v->exp_r };
        for (int i = 0; i < (v->plan ? 1 : 2); i++) {
            int cx = x0 + i * (cw + LV_PAD);
            platform_draw_text_ex(win, head[i], -1, (Point){ cx, y }, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
            *tr_r[i] = (Rect){ cx, y + 20, cw, th };
            tv[i]->base.bounds = *tr_r[i];
            tv[i]->base.visible = true;
            widget_draw((Widget*)tv[i], win);
        }
    }
    textbox_draw_overlay(v->box, win, r);
}

static bool box_changed(LearnView* v) {
    if (v->sel >= v->n) return false;
    const char* a = textbox_get_text(v->box);
    size_t alen = strlen(a);
    return alen != v->span_len || memcmp(a, v->script + v->span_off, alen) != 0;
}

static int list_row_at(LearnView* v, int x, int y) {
    int top = v->list_r.y + 60;
    if (!in_rect(v->list_r, x, y) || y < top) return -1;
    int i = (y - top) / LV_ROW_H + v->list_scroll;
    return i < v->n ? i : -1;
}

static void set_cursor(LearnView* v) {
    int x = v->mx, y = v->my;
    CursorKind k = CURSOR_ARROW;
    if (v->box->dragging || in_rect(v->box_r, x, y)) k = CURSOR_IBEAM;
    else if (table_view_hit_resize(v->mine_tv, x, y) || table_view_hit_resize(v->exp_tv, x, y)) k = CURSOR_RESIZE_H;
    else if (list_row_at(v, x, y) >= 0 || in_rect(v->btn[0], x, y) || in_rect(v->btn[1], x, y) || in_rect(v->btn[2], x, y))
        k = CURSOR_HAND;
    platform_set_cursor(v->win, k);
}

LearnAction learn_view_event(LearnView* v, sEvent* e) {
    if (!v || v->n == 0) return LV_NONE;
    Widget *box = (Widget*)v->box, *mt = (Widget*)v->mine_tv, *et = (Widget*)v->exp_tv;
    bool mouse = e->type == EVT_MOUSE_MOVE || e->type == EVT_MOUSE_DOWN || e->type == EVT_MOUSE_UP ||
                 e->type == EVT_MOUSE_WHEEL;
    if (mouse) { v->mx = e->mouse_x; v->my = e->mouse_y; }
    bool used = mouse;
    LearnAction act = LV_NONE;
    if (e->type == EVT_MOUSE_UP || e->type == EVT_MOUSE_MOVE) {
        widget_handle_event(box, e);   // fine o seguito di una selezione col trascinamento
        widget_handle_event(mt, e);    // fine o seguito di un ridimensionamento di colonna
        widget_handle_event(et, e);
    } else if (e->type == EVT_MOUSE_DOWN) {
        int row = list_row_at(v, e->mouse_x, e->mouse_y);
        for (int i = 0; i < 3 && !act; i++)
            if (in_rect(v->btn[i], e->mouse_x, e->mouse_y)) act = (LearnAction)(LV_CHECK + i);
        if (!act) {
            if (row >= 0) select_exercise(v, row);
            // ognuno prende il fuoco se il clic è suo e lo lascia se è fuori
            widget_handle_event(box, e);
            widget_handle_event(mt, e);
            widget_handle_event(et, e);
        }
    } else if (e->type == EVT_MOUSE_WHEEL) {
        if (in_rect(v->list_r, e->mouse_x, e->mouse_y)) v->list_scroll = SV_MAX(0, v->list_scroll - e->wheel_delta * 3);
        else if (!widget_handle_event(box, e) && !widget_handle_event(mt, e)) widget_handle_event(et, e);
    } else if (e->type == EVT_KEY_DOWN || e->type == EVT_CHAR) {
        if (box->state == WIDGET_STATE_FOCUSED) used = widget_handle_event(box, e);
        else if (mt->state == WIDGET_STATE_FOCUSED) used = widget_handle_event(mt, e);
        else if (et->state == WIDGET_STATE_FOCUSED) used = widget_handle_event(et, e);
        else if (e->type == EVT_KEY_DOWN && (e->key == KEY_UP || e->key == KEY_DOWN) && !e->modifiers) {
            select_exercise(v, SV_CLAMP(v->sel + (e->key == KEY_UP ? -1 : 1), 0, v->n - 1));
            used = true;
        }
    }
    bool edited = box_changed(v);
    if (edited) sync_edit(v);
    if (mouse) set_cursor(v);
    if (v->pending) { act = v->pending; v->pending = LV_NONE; }
    return act ? act : edited ? LV_EDIT : used ? LV_REDRAW : LV_NONE;
}

// Verifica: dbt_check_one esegue la risposta (una SELECT, o con -- @check le modifiche su una copia) e la confronta con l'atteso
void learn_view_check(LearnView* v) {
    if (!v || v->sel >= v->n) return;
    DbtExercise* x = &v->ex[v->sel];
    char d[512], sub[96];
    free_results(v);
    v->plan = false;
    DbtVerdict r = dbt_check_one(x, v->db, textbox_get_text(v->box), &v->mine, &v->expected, d, sizeof(d));
    v->verdict[v->sel] = (signed char)r;
    if ((r == DBT_WRONG || r == DBT_ERROR) && v->tries[v->sel] < 255) v->tries[v->sel]++;
    v->ran = true;
    save_progress(v);
    int miss = 0, extra = 0;
    if (r == DBT_WRONG && v->mine && v->expected) v->diff = dbt_diff(v->expected, v->mine, 20, &miss, &extra);
    if (v->diff && miss + extra == 0) { db_result_free(v->diff); v->diff = NULL; }   // stesse righe: conta l'ordine
    table_view_set_result(v->mine_tv, v->mine);
    table_view_set_result(v->exp_tv, v->diff ? v->diff : v->expected);
    if (!v->mine) {
        bool none = r == DBT_MISSING;
        table_view_set_message(v->mine_tv, TABLE_MSG_ERROR,
                               none ? tr("No answer yet") : r == DBT_NOT_GRADED ? tr("Not graded") : tr("Your query failed"),
                               none ? tr("Write your query in the box above, then press Check or Ctrl+Enter.") : d);
    }
    if (!v->expected && x->sealed) {
        snprintf(sub, sizeof(sub), tr("%d rows, %d columns"), x->rows, x->cols);
        table_view_set_message(v->exp_tv, TABLE_MSG_OK, tr("The expected result is sealed"), sub);
    } else if (!v->expected) {
        table_view_set_message(v->exp_tv, TABLE_MSG_ERROR, tr("No expected result"), d);
    }
    v->msg_kind = r == DBT_CORRECT ? 1 : r == DBT_MISSING || r == DBT_NOT_GRADED || r == DBT_DATA_DIFF ? 3 : 2;
    switch (r) {
        case DBT_CORRECT: snprintf(v->msg, sizeof(v->msg), "%s", tr("Correct: your result matches the expected one.")); break;
        case DBT_WRONG:   snprintf(v->msg, sizeof(v->msg), tr("Wrong: %s"), d); break;
        case DBT_ERROR:   snprintf(v->msg, sizeof(v->msg), tr("Your query failed: %s"), d); break;
        case DBT_MISSING:
        case DBT_DATA_DIFF: snprintf(v->msg, sizeof(v->msg), "%s", d); break;   // IM4: non è sbagliata, i dati non sono quelli del compito
        default:          snprintf(v->msg, sizeof(v->msg), tr("Not graded: %s"), d); break;
    }
    if (r != DBT_CORRECT && v->tries[v->sel] >= 2 && x->hint && *x->hint) {
        size_t l = strlen(v->msg);
        snprintf(v->msg + l, sizeof(v->msg) - l, "\n");
        l = strlen(v->msg);
        snprintf(v->msg + l, sizeof(v->msg) - l, tr("Hint: %s"), x->hint);
    }
}

// Spiega passo passo: il piano di EXPLAIN ANALYZE della risposta, nel database del corso
void learn_view_explain(LearnView* v) {
    if (!v || v->sel >= v->n) return;
    char err[320] = "";
    free_results(v);
    v->plan = v->ran = true;
    QueryResult* r = dbt_use(v->db, err, sizeof(err)) ? dbt_plan_steps(textbox_get_text(v->box), err, sizeof(err)) : NULL;
    // i valori stanno nel blocco delle celle (db_row_set): il testo statico del catalogo non viene liberato
    if (r) for (int i = 0; i < r->num_rows; i++) r->rows[i].cells[2].value = (char*)tr(r->rows[i].cells[2].value);
    v->mine = r;
    table_view_set_result(v->mine_tv, r);
    v->msg_kind = r ? 0 : 2;
    v->msg[0] = 0;
    if (!r) {
        snprintf(v->msg, sizeof(v->msg), tr("Cannot explain this query: %s"), tr(err));
        table_view_set_message(v->mine_tv, TABLE_MSG_ERROR, tr("Cannot explain this query"), tr(err));
    }
}

// ogni modifica della pagina torna nell'editor come una scrittura a mano, così Ctrl+S, il segno di modificato e la
// sessione vedono sempre il testo giusto
void learn_view_write_back(LearnView* v, TextBox* editor) {
    if (v && v->script) textbox_sync_typed(editor, v->script);
}

void learn_view_context(LearnView* v, char* out, size_t n) {
    if (!n) return;
    out[0] = 0;
    if (!v || v->sel < 0 || v->sel >= v->n) return;
    const DbtExercise* x = &v->ex[v->sel];
    const char* res = v->verdict[v->sel] < 0 ? "not checked yet" : dbt_verdict_name((DbtVerdict)v->verdict[v->sel]);
    snprintf(out, n, "Learn exercise: %s\nDatabase: %s\nStudent answer:\n%s\nLast result: %s\n%s\n",
             x->title, v->db, learn_view_answer(v), res, v->msg);
}
