// T1: chat_md da solo. L'altezza misurata (draw=false) è quella disegnata; titoli, elenchi, blocchi di codice
// lunghi che vanno a capo senza spezzare un carattere UTF-8, ** e ` tolti, testo vuoto, blocco non chiuso.
// Piattaforma finta: ogni testo disegnato finisce in g_drawn.
#include "src/widgets/chat_md.h"
#include "src/widgets/theme.h"
#include "harness.h"

static char g_drawn[8192];
static int  g_bad_utf8, g_boxes;

void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; return false; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; g_boxes++; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; }
void platform_set_clip(PlatformWindow* w, Rect r) { (void)w; (void)r; }
void platform_reset_clip(PlatformWindow* w) { (void)w; }
int platform_draw_text_ex(PlatformWindow* w, const char* t, int len, Point p, Color c, int size, FontStyle st) {
    (void)w; (void)c; (void)st; (void)p;
    if (len < 0) len = (int)strlen(t);
    if (len && (t[0] & 0xc0) == 0x80) g_bad_utf8++;                    // un pezzo che comincia a metà carattere
    if (len && (unsigned char)t[len - 1] >= 0xc0) g_bad_utf8++;         // o che finisce col primo byte di uno
    strncat(g_drawn, t, len < (int)(sizeof(g_drawn) - strlen(g_drawn) - 2) ? (size_t)len : 0);
    strcat(g_drawn, "|");
    return size * len / 2;
}
float platform_ui_scale(PlatformWindow* w) { (void)w; return 1; }
void platform_draw_bitmap(PlatformWindow* w, Rect r, const uint32_t* px, int pw, int ph) { (void)w; (void)r; (void)px; (void)pw; (void)ph; }
int platform_measure_text_ex(PlatformWindow* w, const char* t, int len, int size, FontStyle st) {
    (void)w; (void)st; return size * (len < 0 ? (int)strlen(t) : len) / 2; }
int platform_text_height(PlatformWindow* w, int size, FontStyle st) { (void)w; (void)st; return size + 4; }
void platform_set_cursor(PlatformWindow* w, CursorKind c) { (void)w; (void)c; }
void platform_a11y_node(PlatformWindow* w, A11yRole role, const char* name, const char* text, Rect r, int flags) { (void)w; (void)role; (void)name; (void)text; (void)r; (void)flags; }

static const Color FG = { 255, 255, 255, 255 };

// altezza misurata e disegnata devono coincidere, altrimenti la chat taglia o lascia buchi
static int both(const char* t, int w) {
    g_drawn[0] = 0;
    int m = chat_md(NULL, t, 0, 0, w, FG, false);
    int d = chat_md(NULL, t, 10, 50, w, FG, true);
    CHECK(m == d, "altezza misurata %d, disegnata %d per [%.40s] w=%d", m, d, t, w);
    return d;
}

int main(void) {
    CHECK(both("", 300) == 0, "testo vuoto: altezza 0");
    int one = both("ciao", 300);
    CHECK(one > 0, "una riga ha altezza");
    CHECK(strstr(g_drawn, "ciao"), "testo disegnato: %s", g_drawn);

    both("**grassetto** e `codice`", 300);
    CHECK(!strchr(g_drawn, '*') && !strchr(g_drawn, '`'), "** e ` tolti: %s", g_drawn);

    int h = both("# Titolo", 300);
    CHECK(h > 0 && strstr(g_drawn, "Titolo") && !strchr(g_drawn, '#'), "titolo senza #: %s", g_drawn);

    both("- primo\n- secondo", 300);
    CHECK(strstr(g_drawn, "\xe2\x80\xa2") && strstr(g_drawn, "primo") && !strstr(g_drawn, "- "), "elenco col pallino: %s", g_drawn);

    CHECK(both("a\n\nb", 300) > both("a\nb", 300), "la riga vuota aggiunge spazio");

    // parole lunghe a capo: più stretto, più alto
    const char* para = "una frase abbastanza lunga da andare a capo almeno un paio di volte nella chat stretta";
    CHECK(both(para, 120) > both(para, 900), "il testo va a capo quando la chat è stretta");

    // blocco di codice: riquadro, etichetta, righe lunghe a capo, UTF-8 intero
    g_boxes = 0;
    const char* code = "```sql\nSELECT 'àèìòù àèìòù àèìòù àèìòù àèìòù àèìòù àèìòù àèìòù' AS città FROM t;\n```\ndopo";
    int narrow = both(code, 140), wide = both(code, 1200);
    CHECK(g_boxes >= 2, "riquadro del codice disegnato");
    CHECK(narrow > wide, "codice lungo a capo: %d stretto, %d largo", narrow, wide);
    CHECK(strstr(g_drawn, "sql") && strstr(g_drawn, "dopo") && !strstr(g_drawn, "```"), "etichetta e testo dopo il blocco: %s", g_drawn);
    for (int w = 60; w <= 400; w += 7) { g_bad_utf8 = 0; both(code, w); CHECK(!g_bad_utf8, "UTF-8 spezzato a w=%d", w); }

    // blocco senza etichetta e non chiuso: niente ciclo infinito, altezza coerente
    CHECK(both("```\nSELECT 1", 300) > 0, "blocco non chiuso");
    CHECK(both("```", 300) > 0, "solo l'apertura");

    return test_summary("chat_md");
}
