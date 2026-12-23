// Test del campo a riga singola (src/widgets/line_edit.c) senza finestra: piattaforma finta (8 px per byte), appunti veri.
//   make test_line_edit && ./test_line_edit
#include "src/widgets/line_edit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "harness.h"

// ── piattaforma finta ──
static uint64_t g_now = 1000;
uint64_t platform_time_ms(void) { return g_now; }
void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; return false; }
void platform_set_clip(PlatformWindow* w, Rect r) { (void)w; (void)r; }
void platform_reset_clip(PlatformWindow* w) { (void)w; }
static char g_drawn[LINE_EDIT_MAX];                    // ultimo testo disegnato
int platform_draw_text_ex(PlatformWindow* w, const char* t, int len, Point p, Color c, int size, FontStyle st) {
    (void)w; (void)p; (void)c; (void)size; (void)st;
    if (len < 0) len = (int)strlen(t);
    snprintf(g_drawn, sizeof(g_drawn), "%.*s", len, t);
    return 8 * len;
}
float platform_ui_scale(PlatformWindow* w) { (void)w; return 1.0f; }
void platform_draw_bitmap(PlatformWindow* w, Rect r, const uint32_t* px, int pw, int ph) { (void)w; (void)r; (void)px; (void)pw; (void)ph; }
int platform_measure_text_ex(PlatformWindow* w, const char* t, int len, int size, FontStyle st) {
    (void)w; (void)size; (void)st;
    return 8 * (len < 0 ? (int)strlen(t) : len);
}
int platform_text_height(PlatformWindow* w, int size, FontStyle st) { (void)w; (void)st; return size + 4; }
static char* g_clip;
void platform_set_clipboard(PlatformWindow* w, const char* t) { (void)w; free(g_clip); g_clip = strdup(t); }
char* platform_get_clipboard(PlatformWindow* w) { (void)w; return g_clip ? strdup(g_clip) : NULL; }
void platform_a11y_node(PlatformWindow* w, A11yRole r, const char* n, const char* t, Rect b, int f) { (void)w; (void)r; (void)n; (void)t; (void)b; (void)f; }

static LineEdit* le;
static int g_changes;
static void on_change(LineEdit* l, void* ud) { (void)l; (void)ud; g_changes++; }

static bool fire(sEvent e) { return le->base.handle_event(&le->base, &e); }
static bool key(sKeyCode k, int mods) { return fire((sEvent){ .type = EVT_KEY_DOWN, .key = k, .modifiers = mods }); }
static bool ctrl(char c) { return fire((sEvent){ .type = EVT_KEY_DOWN, .key = KEY_LETTER, .character = (uint32_t)c, .modifiers = SV_MOD_CTRL }); }
static void type(uint32_t cp) { fire((sEvent){ .type = EVT_CHAR, .character = cp }); }
static bool mouse(sEventType t, int x, int y, int mods) { return fire((sEvent){ .type = t, .mouse_x = x, .mouse_y = y, .modifiers = mods }); }
static void paste(const char* s) { platform_set_clipboard(NULL, s); ctrl('v'); }
#define IS(s, cur) CHECK(!strcmp(le->text, s) && le->len == (int)strlen(s) && le->cursor == (cur), \
                         "'%s' cursore %d, atteso '%s' %d", le->text, le->cursor, s, cur)

static void test_typing(void) {
    type('a'); type(0xE8); type(0x1F600); type('b');
    IS("aè😀b", 8);
    key(KEY_LEFT, 0); key(KEY_LEFT, 0);
    IS("aè😀b", 3);
    key(KEY_BACKSPACE, 0);
    IS("a😀b", 1);
    key(KEY_DELETE, 0);
    IS("ab", 1);
    key(KEY_HOME, 0); key(KEY_BACKSPACE, 0); key(KEY_LEFT, 0);
    IS("ab", 0);
    key(KEY_END, 0); key(KEY_DELETE, 0); key(KEY_RIGHT, 0);
    IS("ab", 2);
    g_changes = 0;
    le->error = true;
    type('c');
    CHECK(g_changes == 1 && !le->error, "la modifica avvisa e toglie l'errore");
    line_edit_focus(le, false);
    key(KEY_BACKSPACE, 0);
    IS("abc", 3);                                      // senza fuoco i tasti non arrivano
    line_edit_focus(le, true);
}

static void test_selection(void) {
    line_edit_set_text(le, "uno due");
    key(KEY_HOME, 0);
    for (int i = 0; i < 3; i++) key(KEY_RIGHT, SV_MOD_SHIFT);
    ctrl('c');
    CHECK(g_clip && !strcmp(g_clip, "uno"), "copiato '%s'", g_clip ? g_clip : "NULL");
    key(KEY_LEFT, 0);
    IS("uno due", 0);                                  // senza Maiusc si va al bordo della selezione
    key(KEY_END, SV_MOD_SHIFT);
    ctrl('x');
    IS("", 0);
    ctrl('v');
    IS("uno due", 7);
    ctrl('a');
    type('z');
    IS("z", 1);
    paste("a\r\nb\tc");
    IS("zab c", 5);
}

static void test_mouse(void) {
    line_edit_set_text(le, "abcdef");
    key(KEY_HOME, 0);
    int x0 = le->base.bounds.x + 9, y = le->base.bounds.y + 5;
    CHECK(mouse(EVT_MOUSE_DOWN, x0 + 16, y, 0) && le->cursor == 2, "clic: cursore %d", le->cursor);
    mouse(EVT_MOUSE_MOVE, x0 + 32, y, 0);
    mouse(EVT_MOUSE_UP, x0 + 32, y, 0);
    mouse(EVT_MOUSE_MOVE, x0, y, 0);                   // dopo il rilascio non trascina più
    ctrl('c');
    CHECK(!strcmp(g_clip, "cd"), "trascinata la selezione '%s'", g_clip);
    mouse(EVT_MOUSE_DOWN, x0 + 48, y, SV_MOD_SHIFT);
    mouse(EVT_MOUSE_UP, x0 + 48, y, 0);
    ctrl('c');
    CHECK(!strcmp(g_clip, "cdef"), "Maiusc+clic estende: '%s'", g_clip);
    CHECK(!mouse(EVT_MOUSE_DOWN, x0, y + 500, 0) && !line_edit_focused(le), "clic fuori: perde il fuoco");
    line_edit_focus(le, true);
}

static void test_secret(void) {
    line_edit_set_text(le, "pw");
    le->secret = true;
    platform_set_clipboard(NULL, "prima");
    ctrl('a'); ctrl('c'); ctrl('x');
    CHECK(!strcmp(g_clip, "prima"), "una password non si copia: '%s'", g_clip);
    IS("pw", 2);
    le->base.draw(&le->base, le->win);
    CHECK(!strcmp(g_drawn, "**"), "disegnato '%s'", g_drawn);
    le->secret = false;
}

// il campo pieno non spezza mai un carattere di più byte
static void test_full(void) {
    char big[2000];
    for (int shift = 0; shift < 4; shift++) {
        int n = shift;
        memset(big, 'x', (size_t)shift);
        while (n + 4 < (int)sizeof(big)) { memcpy(big + n, "😀", 4); n += 4; }
        big[n] = '\0';
        int want = shift + (LINE_EDIT_MAX - 1 - shift) / 4 * 4;
        line_edit_set_text(le, "");
        paste(big);
        CHECK(le->len == want, "incolla, scarto %d: %d byte, attesi %d", shift, le->len, want);
        line_edit_set_text(le, big);
        CHECK(le->len == want, "set_text, scarto %d: %d byte, attesi %d", shift, le->len, want);
        while (le->len < LINE_EDIT_MAX - 1) type('y');
        type(0xE8);
        CHECK(le->len == LINE_EDIT_MAX - 1 && le->text[le->len - 1] != '\xC3', "pieno: %d byte", le->len);
    }
}

static void test_blink(void) {
    bool v = le->cursor_visible;
    uint64_t t = le->blink_ms;
    CHECK(!line_edit_tick(le, t + 100) && le->cursor_visible == v, "non lampeggia prima del tempo");
    CHECK(line_edit_tick(le, t + 600) && le->cursor_visible != v, "lampeggia");
}

int main(void) {
    int dummy;
    le = line_edit_create("segnaposto");
    CHECK(le != NULL, "line_edit_create");
    if (!le) return test_summary("line_edit");
    le->base.bounds = (Rect){ 10, 10, 200, 28 };
    le->on_change = on_change;
    line_edit_focus(le, true);
    le->base.draw(&le->base, (PlatformWindow*)&dummy);   // da qui ha una finestra: appunti attivi
    CHECK(!strcmp(g_drawn, "segnaposto"), "vuoto: disegnato '%s'", g_drawn);
    test_typing();
    test_selection();
    test_mouse();
    test_secret();
    test_full();
    test_blink();
    widget_destroy(&le->base);
    free(g_clip);
    return test_summary("line_edit");
}
