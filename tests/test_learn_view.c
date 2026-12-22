// Pagina Learn (IM6): l'elenco degli esercizi, la risposta scritta nella casella che torna nello script,
// la correzione (giusta, sbagliata, suggerimento dal secondo errore), l'avanzamento salvato e ricaricato.
// Piattaforma finta: non disegna niente, il disegno serve solo a piazzare i bottoni.
#include "src/widgets/learn_view.c"
#include "harness.h"
#include <time.h>

uint64_t platform_time_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; return false; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; }
void platform_set_clip(PlatformWindow* w, Rect r) { (void)w; (void)r; }
void platform_reset_clip(PlatformWindow* w) { (void)w; }
int platform_draw_text_ex(PlatformWindow* w, const char* t, int len, Point p, Color c, int size, FontStyle st) {
    (void)w; (void)c; (void)st; (void)p; if (len < 0) len = (int)strlen(t); return size * len / 2; }
float platform_ui_scale(PlatformWindow* w) { (void)w; return 1; }
void platform_draw_bitmap(PlatformWindow* w, Rect r, const uint32_t* px, int pw, int ph) { (void)w; (void)r; (void)px; (void)pw; (void)ph; }
int platform_measure_text_ex(PlatformWindow* w, const char* t, int len, int size, FontStyle st) {
    (void)w; (void)st; return size * (len < 0 ? (int)strlen(t) : len) / 2; }
int platform_text_height(PlatformWindow* w, int size, FontStyle st) { (void)w; (void)st; return size + 4; }
void platform_set_clipboard(PlatformWindow* w, const char* t) { (void)w; (void)t; }
char* platform_get_clipboard(PlatformWindow* w) { (void)w; return NULL; }
void platform_set_cursor(PlatformWindow* w, CursorKind c) { (void)w; (void)c; }
bool platform_read_pixels(PlatformWindow* w, Rect r, uint32_t* px) { (void)w; (void)r; (void)px; return false; }

void platform_a11y_node(PlatformWindow* w, A11yRole role, const char* name, const char* text, Rect r, int flags) { (void)w; (void)role; (void)name; (void)text; (void)r; (void)flags; }
static void run(const char* sql) {
    QueryResult* r = db_execute(sql);
    if (!r || !r->success) printf("setup failed: %s -> %s\n", sql, r ? r->error : "null");
    db_result_free(r);
}

static LearnAction type(LearnView* v, const char* s) {
    LearnAction a = LV_NONE;
    for (; *s; s++) {
        sEvent e = { .type = EVT_CHAR, .character = (unsigned char)*s };
        LearnAction r = learn_view_event(v, &e);
        if (r == LV_EDIT) a = r;
    }
    return a;
}

static const char* COURSE =
    "-- @database s\n"
    "-- @exercise Nomi di Roma\n"
    "-- @expect SELECT nome FROM cliente WHERE citta = 'Roma'\n"
    "-- @hint Filtra con WHERE sulla citta\n"
    "\n"
    "-- @exercise Quanti clienti\n"
    "-- @expect SELECT COUNT(*) AS n FROM cliente\n"
    "SELECT 1\n";

int main(void) {
    i18n_set(LANG_EN);
    test_enter_tmpdir();
    if (system("rm -rf sv_learn_test && mkdir -p sv_learn_test/prog") != 0) return 1;
    if (!db_init("sv_learn_test")) return 1;
    run("CREATE DATABASE s");
    run("USE s");
    run("CREATE TABLE cliente (id INT PRIMARY KEY, nome VARCHAR(40), citta VARCHAR(40))");
    run("INSERT INTO cliente VALUES (1, 'Anna', 'Roma'), (2, 'Marco', 'Milano'), (3, 'Lia', 'Roma')");

    LearnView* v = learn_view_create(NULL);
    CHECK(v != NULL, "create");
    learn_view_set_data_dir(v, "sv_learn_test/prog");
    learn_view_load(v, COURSE);
    CHECK(v->n == 2 && v->sel == 0 && !strcmp(v->db, "s"), "two exercises, first chosen, db %s", v->db);
    CHECK(!strcmp(v->ex[1].title, "Quanti clienti") && v->verdict[0] == -1 && v->verdict[1] == -1, "list");
    CHECK(!strcmp(learn_view_answer(v), ""), "first answer empty");

    // la risposta scritta torna nello script e nell'editor, sotto il suggerimento
    learn_view_focus(v, true);
    CHECK(type(v, "SELECT nome FROM cliente") == LV_EDIT, "typing is an edit");
    TextBox* ed = textbox_create(0, 0, 0, 0);
    learn_view_write_back(v, ed);
    const char* hint_at = strstr(textbox_get_text(ed), "-- @hint Filtra con WHERE sulla citta\nSELECT nome FROM cliente\n");
    CHECK(hint_at != NULL, "answer written under the head: %s", textbox_get_text(ed));
    CHECK(v->n == 2 && v->sel == 0 && strstr(learn_view_script(v), "SELECT 1"), "script still has both exercises");

    // sbagliata due volte: il suggerimento arriva solo al secondo errore
    learn_view_check(v);
    CHECK(v->verdict[0] == DBT_WRONG && v->tries[0] == 1 && !strstr(v->msg, "Hint:"), "wrong, no hint: %s", v->msg);
    CHECK(v->diff != NULL, "missing and extra rows shown");
    learn_view_check(v);
    CHECK(strstr(v->msg, "Hint: Filtra con WHERE") != NULL, "hint on second try: %s", v->msg);

    // corretta con il bottone Verifica (piazzato dal disegno)
    type(v, " WHERE citta = 'Roma'");
    learn_view_draw(v, (Rect){ 0, 0, 1200, 800 });
    sEvent click = { .type = EVT_MOUSE_DOWN, .mouse_x = v->btn[0].x + 2, .mouse_y = v->btn[0].y + 2 };
    CHECK(v->btn[0].w > 0 && learn_view_event(v, &click) == LV_CHECK, "Check button");
    learn_view_check(v);
    CHECK(v->verdict[0] == DBT_CORRECT && v->msg_kind == 1, "correct: %s", v->msg);

    // secondo esercizio: risposta che c'è già nello script, sbagliata
    select_exercise(v, 1);
    CHECK(!strcmp(learn_view_answer(v), "SELECT 1"), "second answer: %s", learn_view_answer(v));
    learn_view_check(v);
    CHECK(v->verdict[1] == DBT_WRONG, "second wrong");

    // AS2: il contesto per la chat ha la risposta e l'esito, mai la soluzione
    char ctx[4096];
    learn_view_context(v, ctx, sizeof ctx);
    CHECK(strstr(ctx, "Quanti clienti") && strstr(ctx, "SELECT 1"), "context: %s", ctx);
    CHECK(!strstr(ctx, "COUNT(*)"), "context without the expected query: %s", ctx);
    learn_view_context(v, ctx, 8);
    CHECK(strlen(ctx) < 8, "context truncated");

    // l'avanzamento si ritrova in una pagina nuova con lo stesso corso
    char* saved = strdup(learn_view_script(v));
    LearnView* w = learn_view_create(NULL);
    learn_view_load(w, saved);
    learn_view_set_data_dir(w, "sv_learn_test/prog");
    CHECK(w && w->n == 2 && w->verdict[0] == DBT_CORRECT && w->verdict[1] == DBT_WRONG, "progress reloaded");
    learn_view_load(w, "SELECT 1\n");
    CHECK(w->n == 0, "no exercises");
    sEvent key = { .type = EVT_CHAR, .character = 'x' };
    CHECK(learn_view_event(w, &key) == LV_NONE, "events ignored without exercises");

    free(saved);
    learn_view_destroy(w);
    learn_view_destroy(v);
    widget_destroy((Widget*)ed);
    // una parola più larga della riga va a capo invece di uscire dal bordo, senza spezzare un carattere UTF-8
    Color none = { 0, 0, 0, 0 };
    CHECK(ui_text_wrap(NULL, "abcdefghijkl", 0, 0, 30, none, 10) == 34, "long word wraps on two lines");
    CHECK(ui_text_wrap(NULL, "\xc3\xa0\xc3\xa0", 0, 0, 17, none, 10) == 34, "UTF-8 not cut in half");
    CHECK(ui_text_wrap(NULL, "ab cd", 0, 0, 100, none, 10) == 17, "short text on one line");
    db_shutdown();
    if (system("rm -rf sv_learn_test")) {}
    return test_summary("learn_view");
}
