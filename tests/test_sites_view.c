// Procedura "New site", primo passo: a ogni grandezza della finestra (dal minimo, 820x520) e nelle due lingue i testi
// restano dentro la loro scheda senza toccarsi, le schede dentro il pannello, e Back / Next si possono premere.
// Piattaforma finta: ricorda i testi disegnati, larghi mezzo corpo per byte.
#include "src/widgets/sites_view.c"
#include "harness.h"

static struct { char s[200]; Rect r; } g_txt[256];
static int g_ntxt;

uint64_t platform_time_ms(void) { return 1; }
void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; return false; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; }
void platform_set_clip(PlatformWindow* w, Rect r) { (void)w; (void)r; }
void platform_reset_clip(PlatformWindow* w) { (void)w; }
int platform_text_height(PlatformWindow* w, int size, FontStyle st) { (void)w; (void)st; return size + 4; }
int platform_measure_text_ex(PlatformWindow* w, const char* t, int len, int size, FontStyle st) {
    (void)w; (void)st; return size * (len < 0 ? (int)strlen(t) : len) / 2; }
int platform_draw_text_ex(PlatformWindow* w, const char* t, int len, Point p, Color c, int size, FontStyle st) {
    (void)c;
    if (len < 0) len = (int)strlen(t);
    int tw = platform_measure_text_ex(w, t, len, size, st);
    if (len && g_ntxt < 256) {
        snprintf(g_txt[g_ntxt].s, sizeof(g_txt[0].s), "%.*s", len, t);
        g_txt[g_ntxt++].r = (Rect){p.x, p.y, tw, size + 4};
    }
    return tw;
}
float platform_ui_scale(PlatformWindow* w) { (void)w; return 1; }
void platform_draw_bitmap(PlatformWindow* w, Rect r, const uint32_t* px, int pw, int ph) { (void)w; (void)r; (void)px; (void)pw; (void)ph; }
void platform_set_clipboard(PlatformWindow* w, const char* t) { (void)w; (void)t; }
char* platform_get_clipboard(PlatformWindow* w) { (void)w; return NULL; }
void platform_set_cursor(PlatformWindow* w, CursorKind c) { (void)w; (void)c; }
bool platform_read_pixels(PlatformWindow* w, Rect r, uint32_t* px) { (void)w; (void)r; (void)px; return false; }
void platform_a11y_node(PlatformWindow* w, A11yRole role, const char* name, const char* text, Rect r, int flags) { (void)w; (void)role; (void)name; (void)text; (void)r; (void)flags; }

int platform_file_dialog(PlatformWindow* w, FileDialogKind k, const char* title, const char* filter, const char* initial, char* out, size_t n) {
    (void)w; (void)k; (void)title; (void)filter; (void)initial; (void)out; (void)n; return -1; }
PlatformThread* platform_thread_start(void (*fn)(void* arg), void* arg) { (void)fn; (void)arg; return NULL; }
void platform_thread_join(PlatformThread* t) { (void)t; }
bool sv_random_token(char* out, int bytes) { (void)out; (void)bytes; return false; }   // sta in server.c, che porta con sé tutto il server

static bool inside(Rect a, Rect b) { return a.x >= b.x && a.y >= b.y && a.x + a.w <= b.x + b.w && a.y + a.h <= b.y + b.h; }
static bool touch(Rect a, Rect b) { return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h; }
static void draw(SitesView* v, int W, int H) { g_ntxt = 0; sites_view_draw_overlay(v, W, H); }
static void click(SitesView* v, Rect r) {
    sEvent e = { .type = EVT_MOUSE_DOWN, .mouse_button = SV_MOUSE_LEFT, .mouse_x = r.x + r.w / 2, .mouse_y = r.y + r.h / 2 };
    sites_view_event(v, &e);
}

static void check(SitesView* v, int W, int H, const char* what) {
    int out = 0, over = 0, few = 0, cut = 0, cards = 0, wrong = 0;
    sites_view_command(v, SVC_NEW_SITE);
    draw(v, W, H);
    const Rect* c = v->tpl_rect;
    for (int i = 0; i < NTPL; i++) {
        int in = 0;
        cards += !inside(c[i], v->wiz_panel) || c[i].y + c[i].h > v->btn_next.y - 28;   // 28: la riga dell'errore
        for (int j = 0; j < i; j++) cards += touch(c[i], c[j]);
        for (int t = 0; t < g_ntxt; t++) in += inside(g_txt[t].r, c[i]);
        few += in < 2;                                                                 // almeno titolo e descrizione
    }
    for (int t = 0; t < g_ntxt; t++) {
        Rect r = g_txt[t].r;
        if (r.y < c[0].y || r.y >= v->btn_next.y) continue;
        int in = 0;
        for (int i = 0; i < NTPL; i++) in += inside(r, c[i]);
        if (in != 1 && !out++) printf("  %s %dx%d: fuori dalla scheda \"%s\"\n", what, W, H, g_txt[t].s);
        for (int j = 0; j < t; j++) over += touch(r, g_txt[j].r);
        cut += strstr(g_txt[t].s, "\xe2\x80\xa6") != NULL;
    }
#define CK(cond, msg) CHECK(cond, "%s %dx%d: %s", what, W, H, msg)
    CK(!out, "testi dentro le schede");
    CK(!over, "testi che non si toccano");
    CK(!few, "titolo e descrizione in ogni scheda");
    CK(!cards, "schede nel pannello, separate, sopra Back e Next");
    CK(H < 600 || !cut, "descrizioni intere");
    for (int i = NTPL - 1; i >= 0; i--) {                  // si finisce sul sito statico, che non chiede strumenti
        click(v, v->tpl_rect[i]);
        wrong += tpl_enabled(v, i) && v->tpl != i;
    }
    CK(!wrong, "un clic sceglie la sua scheda");
    click(v, v->btn_next);
    CK(v->step == 1, "Next va al secondo passo");
#undef CK
}

int main(void) {
    static const int size[][2] = { {820, 520}, {1024, 600}, {1280, 800}, {1920, 1080} };
    SitesView* v = sites_view_create(NULL);
    for (int k = 0; k < 4; k++) {                          // lingua per strumenti presenti o mancanti
        SitesEnv env = { .web_dir = "", .default_web_dir = "/nessuna", .ini_path = "", .port = 8080, .mysql_port = 3306,
                         .have_composer = k & 1, .have_npm = k & 1 };
        i18n_set(k & 2 ? LANG_IT : LANG_EN);
        sites_view_reload(v, &env);
        for (int s = 0; s < 4; s++)
            check(v, size[s][0], size[s][1], k == 0 ? "en, senza strumenti" : k == 1 ? "en" : k == 2 ? "it, senza strumenti" : "it");
        bool step = false;                                 // anche i nomi dei passi seguono la lingua
        for (int t = 0; t < g_ntxt; t++) step |= !strcmp(g_txt[t].s, k & 2 ? "Nome e impostazioni" : "Name & settings");
        CHECK(step, "nome del passo non nella lingua scelta (%s)", k & 2 ? "it" : "en");
    }
    sites_view_destroy(v);
    return test_summary("sites_view");
}
