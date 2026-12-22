// Test dell'editor SQL (src/widgets/textbox.c) senza finestra: le funzioni della piattaforma sono finte (misure fisse,
// disegno che non fa niente). Dump grandi caricati per intero, Invio in fondo, limite di 16 MB, memoria dell'annulla,
// tempo di disegno con un testo di molti MB.
//   make test_textbox && ./test_textbox
#include "src/widgets/textbox.h"
#include "src/app/sql_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "harness.h"

// ── piattaforma finta ──
uint64_t platform_time_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; return false; }
void platform_set_clip(PlatformWindow* w, Rect r) { (void)w; (void)r; }
void platform_reset_clip(PlatformWindow* w) { (void)w; }
// i pezzi disegnati, registrati quando g_rec (testo e x) per controllare dove cade ogni carattere
static int g_rec, g_nrec;
static struct { char s[16]; int x; } g_drawn[64];
int platform_draw_text_ex(PlatformWindow* w, const char* t, int len, Point p, Color c, int size, FontStyle st) {
    (void)w; (void)c; (void)size; (void)st;
    if (len < 0) len = (int)strlen(t);
    if (g_rec && g_nrec < 64) { snprintf(g_drawn[g_nrec].s, sizeof(g_drawn[0].s), "%.*s", len, t); g_drawn[g_nrec++].x = p.x; }
    return 8 * len;
}
static float g_scale = 1.0f;
float platform_ui_scale(PlatformWindow* w) { (void)w; return g_scale; }
void platform_draw_bitmap(PlatformWindow* w, Rect r, const uint32_t* px, int pw, int ph) { (void)w; (void)r; (void)px; (void)pw; (void)ph; }
int platform_measure_text_ex(PlatformWindow* w, const char* t, int len, int size, FontStyle st) {
    (void)w; (void)size; (void)st;
    return 8 * (len < 0 ? (int)strlen(t) : len);
}
int platform_text_height(PlatformWindow* w, int size, FontStyle st) { (void)w; (void)st; return size + 4; }
void platform_set_clipboard(PlatformWindow* w, const char* t) { (void)w; (void)t; }
char* platform_get_clipboard(PlatformWindow* w) { (void)w; return NULL; }
void platform_a11y_node(PlatformWindow* w, A11yRole r, const char* n, const char* t, Rect b, int f) { (void)w; (void)r; (void)n; (void)t; (void)b; (void)f; }

static int g_limit_calls;
static void on_limit(void* ud) { (void)ud; g_limit_calls++; }

// un dump come quelli di mysqldump: intestazione, commenti a blocchi, una INSERT per riga
static char* make_dump(int rows, size_t* len) {
    size_t cap = (size_t)rows * 80 + 4096, n = 0;
    char* s = malloc(cap);
    n += (size_t)snprintf(s + n, cap - n, "/*!40101 SET NAMES utf8mb4 */;\n-- dump\nCREATE TABLE t (\n  id int NOT NULL,\n  name varchar(40),\n  PRIMARY KEY (id)\n);\n");
    for (int i = 0; i < rows; i++) n += (size_t)snprintf(s + n, cap - n, "INSERT INTO t VALUES (%d, 'nome %d; con punto e virgola', 12.50);\n", i, i);
    *len = n;
    return s;
}

static long long undo_bytes(const TextBox* tb) {
    long long b = 0;
    for (int i = 0; i < tb->undo_count; i++) b += tb->undo[i].len;
    return b;
}

static double ms_since(uint64_t t0) { return (double)(platform_time_ms() - t0); }

int main(void) {
    TextBox* tb = textbox_create(0, 0, 1200, 800);
    CHECK(tb != NULL, "textbox created");
    tb->on_limit = on_limit;
    PlatformWindow* win = (PlatformWindow*)tb;          // (le funzioni finte non la usano)

    // 1. un dump di 20 000 righe (circa 1,3 MB) entra per intero: prima si fermava a 64 KB, circa 700 righe
    size_t dl;
    char* dump = make_dump(20000, &dl);
    textbox_set_text(tb, dump);
    CHECK(tb->text_len == (int)dl && !strcmp(textbox_get_text(tb), dump), "20000-line dump loaded whole: %d of %zu bytes", tb->text_len, dl);
    CHECK(tb->num_lines == 20008, "all the lines are there: %d", tb->num_lines);

    // 2. Invio in fondo aggiunge una riga (prima: il cursore andava a capo e la riga non c'era)
    textbox_focus(tb, true);
    tb->cursor_pos = tb->text_len;
    tb->sel_anchor = -1;
    int lines0 = tb->num_lines, len0 = tb->text_len;
    sEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EVT_KEY_DOWN;
    ev.key = KEY_ENTER;
    tb->base.handle_event((Widget*)tb, &ev);
    CHECK(tb->num_lines == lines0 + 1 && tb->text_len > len0 && tb->text[tb->text_len - 1] == '\n' && tb->cursor_pos == tb->text_len,
          "Enter at the end adds a line: %d -> %d lines, %d -> %d bytes", lines0, tb->num_lines, len0, tb->text_len);
    textbox_insert(tb, "SELECT COUNT(*) FROM t;");
    CHECK(strstr(textbox_get_text(tb) + len0, "SELECT COUNT(*) FROM t;") != NULL, "typing after the dump works");

    // 3. il disegno con un testo grande: le analisi di tutto il testo non si rifanno a ogni frame
    uint64_t t0 = platform_time_ms();
    for (int f = 0; f < 200; f++) tb->base.draw((Widget*)tb, win);
    double per_frame = ms_since(t0) / 200;
    CHECK(per_frame < 5, "200 frames of a %d-line text: %.2f ms each", tb->num_lines, per_frame);
    tb->scroll_y = tb->num_lines - 10;                   // in fondo, e poi su e giù
    t0 = platform_time_ms();
    for (int f = 0; f < 200; f++) { tb->scroll_y = tb->num_lines - 10 - (f % 50); tb->base.draw((Widget*)tb, win); }
    CHECK(ms_since(t0) / 200 < 10, "scrolling at the end of the text: %.2f ms per frame", ms_since(t0) / 200);

    // 4. il limite: 16 MB. Oltre, la modifica non si fa per niente (né metà testo né il cursore spostato)
    size_t big = (size_t)TEXTBOX_MAX_LEN - 100;
    char* huge = malloc(big + 1);
    for (size_t i = 0; i < big; i++) huge[i] = (i % 80 == 79) ? '\n' : 'x';
    huge[big] = '\0';
    textbox_set_text(tb, huge);
    CHECK(tb->text_len == (int)big, "a text just under 16 MB is accepted: %d", tb->text_len);
    tb->cursor_pos = tb->text_len;
    int before_len = tb->text_len, before_cur = tb->cursor_pos, calls = g_limit_calls;
    char add[300];
    memset(add, 'y', sizeof(add) - 1);
    add[sizeof(add) - 1] = '\0';
    textbox_insert(tb, add);
    CHECK(tb->text_len == before_len && tb->cursor_pos == before_cur && g_limit_calls == calls + 1,
          "an edit past the limit is refused whole and reported: %d bytes, cursor %d, %d reports", tb->text_len, tb->cursor_pos, g_limit_calls - calls);
    textbox_insert(tb, "\n");
    CHECK(tb->text_len == before_len + 1, "a small edit within the limit still works: %d", tb->text_len);
    char* over = malloc((size_t)TEXTBOX_MAX_LEN + 10);
    memset(over, 'z', (size_t)TEXTBOX_MAX_LEN + 9);
    over[TEXTBOX_MAX_LEN + 9] = '\0';
    calls = g_limit_calls;
    textbox_set_text(tb, over);
    CHECK(tb->text_len == before_len + 1 && g_limit_calls == calls + 1, "a text over 16 MB is not loaded (not truncated): %d", tb->text_len);
    free(over);

    // 5. annulla: le copie del testo restano entro TEXTBOX_UNDO_BYTES, e l'ultimo passo si annulla sempre
    for (int i = 0; i < 12; i++) textbox_replace_text(tb, 0, 1, i % 2 ? "a" : "b", false);
    CHECK(undo_bytes(tb) <= TEXTBOX_UNDO_BYTES && tb->undo_count >= 1, "undo copies of a 16 MB text stay within budget: %lld MB in %d steps",
          undo_bytes(tb) >> 20, tb->undo_count);
    textbox_set_text(tb, "SELECT 1;");
    textbox_replace_text(tb, 0, 6, "UPDATE", false);
    CHECK(!strcmp(textbox_get_text(tb), "UPDATE 1;"), "small edits: %s", textbox_get_text(tb));

    // 6. scala 125 %: il font avanza di una larghezza che non è un multiplo di char_w; ogni carattere va disegnato
    //    nella sua colonna (prima "(" e "," finivano dentro le lettere prima)
    const char* T = "SELECT f(a,b);";
    textbox_set_text(tb, T);
    tb->scroll_x = tb->scroll_y = 0;
    g_scale = 1.25f; g_rec = 1; g_nrec = 0;
    tb->base.draw((Widget*)tb, win);
    int xs = -1, bad = 0, one = 0;                      // xs = x della S iniziale; i numeri di riga non sono in T
    for (int i = 0; i < g_nrec; i++) if (!strcmp(g_drawn[i].s, "S")) xs = g_drawn[i].x;
    for (int i = 0; i < g_nrec; i++) {
        const char* at = strstr(T, g_drawn[i].s);
        if (!at || g_drawn[i].x < xs) continue;
        if (strlen(g_drawn[i].s) != 1) { bad++; continue; }
        one++;
        if (g_drawn[i].s[0] != 'E' && g_drawn[i].x != xs + (int)(at - T) * tb->char_w) bad++;
    }
    CHECK(xs >= 0 && bad == 0 && one == 13, "at 125%% every character is drawn alone in its column: %d pieces, %d off", one, bad);
    g_scale = 1.0f; g_nrec = 0;
    tb->base.draw((Widget*)tb, win);
    int pieces = 0;
    for (int i = 0; i < g_nrec; i++) if (strstr(T, g_drawn[i].s)) pieces++;
    CHECK(pieces > 0 && pieces < 13, "at 100%% a token is drawn in one piece: %d pieces", pieces);
    g_rec = 0;

    // 7. doppio clic e trascinamento: la selezione cresce di parole intere, in avanti e all'indietro;
    //    triplo clic e trascinamento: righe intere
    const char* W = "alpha beta gamma delta\nsecond line\nthird";
    textbox_set_text(tb, W);
    tb->scroll_x = tb->scroll_y = 0;
    g_rec = 1; g_nrec = 0;
    tb->base.draw((Widget*)tb, win);
    int x0 = -1;
    for (int i = 0; i < g_nrec; i++) if (!strcmp(g_drawn[i].s, "alpha")) x0 = g_drawn[i].x;
    g_rec = 0;
    int y0 = tb->base.bounds.y + tb->pad_top + tb->line_height / 2;
    #define XAT(col) (x0 + (col) * tb->char_w + 1)
    sEvent me;
    memset(&me, 0, sizeof(me));
    me.mouse_button = SV_MOUSE_LEFT;
    char sel[64];
    #define SEL() (snprintf(sel, sizeof(sel), "%.*s", SV_MAX(tb->sel_anchor, tb->cursor_pos) - SV_MIN(tb->sel_anchor, tb->cursor_pos), \
                            tb->text + SV_MIN(tb->sel_anchor, tb->cursor_pos)), sel)
    #define MOUSE(t, col, line) (me.type = (t), me.mouse_x = XAT(col), me.mouse_y = y0 + (line) * tb->line_height, \
                                 tb->base.handle_event((Widget*)tb, &me))
    tb->last_click_ms = 0;
    MOUSE(EVT_MOUSE_DOWN, 7, 0); MOUSE(EVT_MOUSE_UP, 7, 0); MOUSE(EVT_MOUSE_DOWN, 7, 0);
    CHECK(x0 >= 0 && !strcmp(SEL(), "beta"), "double click selects the word: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 19, 0);
    CHECK(!strcmp(SEL(), "beta gamma delta"), "dragging right takes the whole words passed: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 2, 0);
    CHECK(!strcmp(SEL(), "alpha beta") && tb->cursor_pos == 0, "dragging left takes whole words and keeps the first: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 8, 0);
    CHECK(!strcmp(SEL(), "beta"), "back on the first word: only that word: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 3, 1);
    CHECK(!strcmp(SEL(), "beta gamma delta\nsecond"), "dragging to the next line ends on a whole word: '%s'", sel);
    MOUSE(EVT_MOUSE_UP, 3, 1);
    MOUSE(EVT_MOUSE_MOVE, 20, 0);
    CHECK(!strcmp(SEL(), "beta gamma delta\nsecond"), "after release moving does nothing: '%s'", sel);
    tb->last_click_ms = 0;
    MOUSE(EVT_MOUSE_DOWN, 3, 1); MOUSE(EVT_MOUSE_UP, 3, 1); MOUSE(EVT_MOUSE_DOWN, 3, 1); MOUSE(EVT_MOUSE_UP, 3, 1);
    MOUSE(EVT_MOUSE_DOWN, 3, 1);
    CHECK(!strcmp(SEL(), "second line\n"), "triple click selects the line: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 1, 2);
    CHECK(!strcmp(SEL(), "second line\nthird"), "dragging after a triple click takes whole lines: '%s'", sel);
    MOUSE(EVT_MOUSE_MOVE, 1, 0);
    CHECK(!strcmp(SEL(), "alpha beta gamma delta\nsecond line\n"), "and upwards: '%s'", sel);
    MOUSE(EVT_MOUSE_UP, 1, 0);
    tb->last_click_ms = 0;
    MOUSE(EVT_MOUSE_DOWN, 2, 0); MOUSE(EVT_MOUSE_MOVE, 8, 0);
    CHECK(!strcmp(SEL(), "pha be"), "a single click still drags by character: '%s'", sel);
    MOUSE(EVT_MOUSE_UP, 8, 0);

    // Q3: il lettore di schermo scrive tutto il campo in un colpo (UIA SetValue / AT-SPI SetTextContents)
    textbox_set_text(tb, "SELECT 1;\nSELECT 2;");
    tb->cursor_pos = 3; tb->sel_anchor = -1;
    memset(&ev, 0, sizeof(ev));
    ev.type = EVT_CHAR; ev.text = "say 'hi' (x";
    tb->base.handle_event((Widget*)tb, &ev);
    CHECK(!strcmp(tb->text, "say 'hi' (x") && tb->cursor_pos == tb->text_len && !tb->popup_open,
          "the reader's text replaces the field as is: '%s', cursor %d", tb->text, tb->cursor_pos);
    ev.text = "";
    tb->base.handle_event((Widget*)tb, &ev);
    CHECK(tb->text_len == 0, "an empty value clears the field: '%s'", tb->text);

    // 8. scrivere in mezzo a un dump di quasi 16 MB: indice delle righe e lessico non si rifanno per intero a ogni tasto
    free(dump);
    dump = make_dump(200000, &dl);                      // circa 13 MB
    textbox_set_text(tb, dump);
    tb->cursor_pos = tb->line_starts[tb->num_lines / 2];
    tb->sel_anchor = -1;
    tb->base.draw((Widget*)tb, win);
    memset(&ev, 0, sizeof(ev));
    ev.type = EVT_CHAR;
    t0 = platform_time_ms();
    for (int k = 0; k < 100; k++) {
        ev.character = (k % 10 == 9) ? '\'' : (uint32_t)('a' + k % 26);
        tb->base.handle_event((Widget*)tb, &ev);
        tb->base.draw((Widget*)tb, win);
    }
    double per_key = ms_since(t0) / 100;
#ifdef SV_COVERAGE
    const double key_ms = 400;   // -O0 --coverage: ~90 ms anche senza regressione
#else
    const double key_ms = 40;
#endif
    // ~4 ms qui, fino a 24 sui runner condivisi della release; la regressione da cogliere è il vecchio ~90 ms
    CHECK(per_key < key_ms, "typing in the middle of a %d-line text: %.2f ms per key and frame", tb->num_lines, per_key);
    ev.type = EVT_KEY_DOWN; ev.key = KEY_ENTER;
    t0 = platform_time_ms();
    for (int k = 0; k < 50; k++) { tb->base.handle_event((Widget*)tb, &ev); tb->base.draw((Widget*)tb, win); }
    CHECK(ms_since(t0) / 50 < key_ms, "Enter in the middle: %.2f ms per key and frame", ms_since(t0) / 50);
    // una selezione su più righe sostituita da un carattere
    tb->sel_anchor = tb->line_starts[tb->num_lines / 3];
    tb->cursor_pos = tb->line_starts[tb->num_lines / 3 + 4] + 2;
    ev.type = EVT_CHAR; ev.character = 'x';
    tb->base.handle_event((Widget*)tb, &ev);
    tb->base.draw((Widget*)tb, win);
    // lo statement evidenziato (diviso da poco prima del cursore) è quello del calcolo su tutto il testo
    {
        SqlRange r;
        bool found = sql_statement_at(tb->text, tb->text_len, tb->cursor_pos, &r);
        int l0 = 0, l1 = 0;
        for (int i = 0; found && i < SV_MAX(r.code_start, r.end_semi - 1); i++)
            if (tb->text[i] == '\n') { if (i < r.code_start) l0++; l1++; }
        CHECK(found && tb->st_l0 == l0 && tb->st_l1 == l1, "the highlighted statement is lines %d-%d (expected %d-%d)", tb->st_l0, tb->st_l1, l0, l1);
    }
    // l'indice incrementale è uguale a quello rifatto da capo
    {
        int n = 1, wrong = tb->line_starts[0] != 0;
        for (int i = 0; i < tb->text_len; i++) if (tb->text[i] == '\n') { if (n >= tb->num_lines || tb->line_starts[n] != i + 1) wrong++; n++; }
        CHECK(n == tb->num_lines && !wrong, "the line index after the edits matches the text: %d of %d lines, %d wrong", n, tb->num_lines, wrong);
    }

    // 9. le scritture della pagina Learn: sync_typed cambia solo il pezzo diverso, le scritture vicine fanno un solo
    //    passo da annullare, replace_text è un passo a sé, clear_history dimentica tutto
    {
        sEvent z;
        memset(&z, 0, sizeof(z));
        z.type = EVT_KEY_DOWN; z.key = KEY_LETTER; z.character = 'z'; z.modifiers = SV_MOD_CTRL;
        textbox_focus(tb, true);
        textbox_set_text(tb, "SELECT 1; -- è");
        textbox_clear_history(tb);
        CHECK(tb->undo_count == 0 && tb->redo_count == 0, "clear_history forgets undo and redo: %d %d", tb->undo_count, tb->redo_count);
        textbox_replace_text(tb, 7, 8, "42", true);
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 42; -- è") && tb->sel_anchor == 7, "replace_text puts the text in place and selects it: '%s'", textbox_get_text(tb));
        tb->sel_anchor = -1;
        tb->cursor_pos = 2;
        textbox_sync_typed(tb, "SELECT 420; -- è");
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 420; -- è") && tb->cursor_pos == 10, "sync_typed rewrites only the change, the cursor after it: '%s', cursor %d", textbox_get_text(tb), tb->cursor_pos);
        textbox_sync_typed(tb, "SELECT 420; -- \xC4\xA8");   // è (C3 A8) e Ĩ (C4 A8) finiscono con lo stesso byte
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 420; -- \xC4\xA8") && tb->cursor_pos == 17, "the cursor ends after the whole letter, not in its middle: cursor %d", tb->cursor_pos);
        int n0 = tb->undo_count;
        textbox_sync_typed(tb, "SELECT 420; -- \xC4\xA8");
        CHECK(tb->undo_count == n0, "sync_typed with the same text does nothing: %d undo steps", tb->undo_count);
        tb->base.handle_event((Widget*)tb, &z);
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 42; -- è"), "one undo takes back both synced writes: '%s'", textbox_get_text(tb));
        tb->base.handle_event((Widget*)tb, &z);
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 1; -- è"), "a second undo takes back replace_text: '%s'", textbox_get_text(tb));
        tb->base.handle_event((Widget*)tb, &z);
        CHECK(!strcmp(textbox_get_text(tb), "SELECT 1; -- è"), "nothing to undo before clear_history: '%s'", textbox_get_text(tb));
    }

    // 10. barre dell'editor: larghezza del contenuto (riga più lunga + 4 colonne), in cache su edit_seq; le riserve
    //     delle barre restringono l'area del testo e le righe visibili
    {
        char l50[64]; memset(l50, 'a', 50); l50[50] = 0;
        char t50[128]; snprintf(t50, sizeof t50, "x\n%s\ny", l50);
        textbox_set_text(tb, t50);
        CHECK(textbox_content_width(tb) == 54 * tb->char_w, "content width of a 50-char line: %d", textbox_content_width(tb));
        char t80[128]; memset(t80, 'b', 80); t80[80] = 0;
        textbox_set_text(tb, t80);
        CHECK(textbox_content_width(tb) == 84 * tb->char_w, "content width follows the new text: %d", textbox_content_width(tb));
        size_t dl2; char* d2 = make_dump(20000, &dl2);
        textbox_set_text(tb, d2);
        uint64_t tcw = platform_time_ms();
        int sum = 0;
        for (int i = 0; i < 1000; i++) sum += textbox_content_width(tb);
        CHECK(sum > 0 && ms_since(tcw) < 5, "1000 content widths of %d lines: %.2f ms", tb->num_lines, ms_since(tcw));
        free(d2);
        textbox_set_text(tb, "SELECT 1;");
        int w0 = textbox_text_width(tb), v0 = textbox_visible_lines(tb);
        tb->reserve_r = 100;
        CHECK(textbox_text_width(tb) == w0 - 100, "reserve_r shrinks the text area: %d -> %d", w0, textbox_text_width(tb));
        tb->reserve_b = 2 * tb->line_height;
        CHECK(textbox_visible_lines(tb) == v0 - 2, "reserve_b hides two lines: %d -> %d", v0, textbox_visible_lines(tb));
        tb->reserve_r = tb->reserve_b = 0;
    }

    // 11. minimappa: prima riga mostrata, riga sotto il mouse, clic che centra, costo di disegno
    {
        char* mtxt = malloc(1000 * 10 + 1); char* q = mtxt;
        for (int i = 0; i < 1000; i++) { memcpy(q, "SELECT 1;\n", 10); q += 10; }
        *q = '\0';
        textbox_set_text(tb, mtxt);
        tb->minimap = 1;
        int n = tb->num_lines, v = textbox_visible_lines(tb);
        tb->scroll_y = 0;
        CHECK(textbox_minimap_first(tb, 400) == 0, "minimap_first top: %d", textbox_minimap_first(tb, 400));
        tb->scroll_y = n - v;
        CHECK(textbox_minimap_first(tb, 400) == n - 200, "minimap_first bottom: %d (n %d)", textbox_minimap_first(tb, 400), n);
        tb->scroll_y = (n - v) / 2;
        int mid = textbox_minimap_first(tb, 400);
        CHECK(mid >= (n - 200) / 2 - 1 && mid <= (n - 200) / 2 + 1, "minimap_first middle: %d", mid);
        tb->scroll_y = 0;
        CHECK(textbox_minimap_line_at(tb, 400, 10) == 5, "minimap_line_at y10: %d", textbox_minimap_line_at(tb, 400, 10));
        CHECK(textbox_minimap_line_at(tb, 400, 5000) == n - 1, "minimap_line_at past end: %d", textbox_minimap_line_at(tb, 400, 5000));
        // clic sulla riga 500 della striscia (la striscia mostra righe 0..: first 0 con scroll 0)
        memset(&ev, 0, sizeof ev);
        ev.type = EVT_MOUSE_DOWN; ev.mouse_button = SV_MOUSE_LEFT;
        ev.mouse_x = tb->base.bounds.x + tb->base.bounds.w - tb->reserve_r - MINIMAP_W / 2;
        ev.mouse_y = tb->base.bounds.y + 150 * 2;
        tb->last_click_ms = 0;
        tb->base.handle_event((Widget*)tb, &ev);
        CHECK(tb->scroll_y == 150 - v / 2 || (150 - v / 2 < 0 && tb->scroll_y == 0),
              "minimap click centers line 150: scroll %d (v %d)", tb->scroll_y, v);
        ev.type = EVT_MOUSE_UP; tb->base.handle_event((Widget*)tb, &ev);
        textbox_set_text(tb, "SELECT 1;\n");
        CHECK(textbox_minimap_first(tb, 400) == 0, "minimap_first short text");
        textbox_set_text(tb, dump);
        uint64_t mt0 = platform_time_ms();
        for (int f = 0; f < 200; f++) tb->base.draw((Widget*)tb, win);
        double mpf = ms_since(mt0) / 200;
        CHECK(mpf < 5, "minimap on, 200 frames of %d lines: %.2f ms each", tb->num_lines, mpf);
        tb->minimap = 0;
        free(mtxt);
    }

    free(huge);
    free(dump);
    widget_destroy((Widget*)tb);
    if (g_fail) { printf("textbox tests: %d of %d checks FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d textbox checks passed\n", g_tests, g_tests);
    return 0;
}
