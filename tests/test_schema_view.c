// Designer (diagramma ER): percorsi delle relazioni e costo di un frame con molte tabelle.
//  - ogni linea ER è fatta di tratti orizzontali e verticali e parte dal lato di un'entità;
//  - spostando una tabella di un pixel le linee si muovono di poco (niente salti), e vicino alla
//    soglia tra percorso a Z e a C l'isteresi impedisce che il percorso cambi a ogni pixel;
//  - un frame con 300 tabelle chiede alla piattaforma poche migliaia di rettangoli (prima 238 mila:
//    ventole al massimo), sia con i poligoni disegnati dalla piattaforma sia senza (Windows).
// Piattaforma finta: conta le chiamate, non disegna niente.
#include "src/widgets/schema_view.c"
#include "harness.h"
#include <math.h>
#include "er_route_checks.h"
#include <time.h>

static long n_fill, n_poly;
static bool poly_ok = true;

uint64_t platform_time_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void platform_fill_rect(PlatformWindow* w, Rect r, Color c) { (void)w; (void)r; (void)c; n_fill++; }
bool platform_fill_polygon(PlatformWindow* w, const float* xy, int n, Color c) { (void)w; (void)xy; (void)n; (void)c; n_poly++; return poly_ok; }
void platform_fill_rect_rounded(PlatformWindow* w, Rect r, Color c, int rad) { (void)w; (void)r; (void)c; (void)rad; n_fill++; }
void platform_draw_rect(PlatformWindow* w, Rect r, Color c, int t) { (void)w; (void)r; (void)c; (void)t; n_fill++; }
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

static void run(const char* sql) {
    QueryResult* r = db_execute(sql);
    if (!r || !r->success) printf("setup failed: %s -> %s\n", sql, r ? r->error : "null");
    db_result_free(r);
}

static bool near(float a, float b) { return fabsf(a - b) < 0.01f; }

// tratti orizzontali o verticali; estremi sul lato sinistro o destro delle due entità
static int check_shapes(SchemaView* v) {
    int bad = 0;
    for (int k = 0; k < v->m.nr; k++) {
        const SmRel* r = &v->m.r[k];
        RelGeo g;
        rel_geo(v, k, &g);
        for (int i = 0; i + 1 < g.n; i++)
            if (!near(g.p[i][0], g.p[i + 1][0]) && !near(g.p[i][1], g.p[i + 1][1])) {
                if (bad++ < 3) printf("  %s -> %s: oblique segment %d\n", v->m.t[r->child].name, v->m.t[r->parent].name, i);
            }
        if (r->child == r->parent) continue;
        float ax, ay, aw, ah, bx, by, bw, bh;
        anchor(v, r->child, &ax, &ay, &aw, &ah);
        anchor(v, r->parent, &bx, &by, &bw, &bh);
        const float* s = g.p[0];
        const float* e = g.p[g.n - 1];
        bool sa = (near(s[0], ax) || near(s[0], ax + aw)) && s[1] >= ay - 0.01f && s[1] <= ay + ah + 0.01f;
        bool eb = (near(e[0], bx) || near(e[0], bx + bw)) && e[1] >= by - 0.01f && e[1] <= by + bh + 0.01f;
        if (!sa || !eb) {
            if (bad++ < 3) printf("  %s -> %s: end not on an entity side\n", v->m.t[r->child].name, v->m.t[r->parent].name);
        }
    }
    return bad;
}

// il punto della spezzata più lontano dalla volta prima (stesso numero di punti)
static float moved(const RelGeo* a, const RelGeo* b) {
    if (a->n != b->n) return 1e9f;
    float d = fmaxf(fabsf(a->mx - b->mx), fabsf(a->my - b->my));
    for (int i = 0; i < a->n; i++) d = fmaxf(d, fmaxf(fabsf(a->p[i][0] - b->p[i][0]), fabsf(a->p[i][1] - b->p[i][1])));
    return d;
}

// sposta la tabella c a pixel e controlla le relazioni k che la toccano: senza cambio di percorso
// nessun punto salta; restituisce lo spostamento più grande, conta i cambi di percorso
static float sweep(SchemaView* v, int c, int dx, int dy, int steps, int* switches) {
    float worst = 0;
    RelGeo* prev = calloc((size_t)v->m.nr, sizeof(RelGeo));
    int* mode = calloc((size_t)v->m.nr, sizeof(int));
    for (int k = 0; k < v->m.nr; k++) { rel_geo(v, k, &prev[k]); mode[k] = v->ri[k].mode; }
    for (int s = 0; s < steps; s++) {
        v->m.t[c].x += dx; v->m.t[c].y += dy;
        for (int k = 0; k < v->m.nr; k++) {
            if (v->m.r[k].child != c && v->m.r[k].parent != c) continue;
            RelGeo g;
            rel_geo(v, k, &g);
            if (v->ri[k].mode != mode[k]) (*switches)++;
            else worst = fmaxf(worst, moved(&prev[k], &g));
            prev[k] = g;
            mode[k] = v->ri[k].mode;
        }
    }
    free(prev);
    free(mode);
    return worst;
}

static double frame_ms(SchemaView* v, Rect r, int frames) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int f = 0; f < frames; f++) {
        sEvent e = { .type = EVT_MOUSE_MOVE, .mouse_x = 300 + f * 37, .mouse_y = 200 + f * 23 };
        schema_view_event(v, &e);
        schema_view_draw(v, r);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    return ((double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6) / frames;
}

static double lin(int v) { double c = v / 255.0; return c <= 0.03928 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
static double contrast(Color a, Color b) {
    double la = 0.2126 * lin(a.r) + 0.7152 * lin(a.g) + 0.0722 * lin(a.b);
    double lb = 0.2126 * lin(b.r) + 0.7152 * lin(b.g) + 0.0722 * lin(b.b);
    return (la > lb ? la + 0.05 : lb + 0.05) / (la > lb ? lb + 0.05 : la + 0.05);
}

static int box_overlaps(const SchemaView* v) {   // DS3: riquadri interi che si toccano
    int n = 0;
    for (int i = 0; i < v->m.nt; i++)
        for (int j = i + 1; j < v->m.nt; j++) {
            const SmTable *a = &v->m.t[i], *b = &v->m.t[j];
            if (a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h) n++;
        }
    return n;
}

static int parents_right(const SchemaView* v) {   // figli a sinistra del genitore (anelli esclusi)
    int n = 0;
    for (int k = 0; k < v->m.nr; k++) {
        const SmRel* r = &v->m.r[k];
        if (r->child != r->parent && v->m.t[r->parent].x >= v->m.t[r->child].x) n++;
    }
    return n;
}

// relazioni instradate dal router e quante passano sopra una tabella che non è un loro estremo
static int er_crossings_all(SchemaView* v, int* routed, bool all) {
    int bad = 0;
    *routed = 0;
    for (int k = 0; k < v->m.nr; k++) {
        RelGeo g;
        rel_geo(v, k, &g);
        if (v->rc[k].ok == 1) (*routed)++;
        else if (!all) continue;
        for (int i = 0; i < v->m.nt; i++) {
            int s0 = i == v->m.r[k].child ? 1 : 0, s1 = i == v->m.r[k].parent ? g.n - 2 : g.n - 1;
            ErBox b[2];
            int nb = er_boxes(v, i, 0, b);
            for (int s = s0; s < s1; s++)
                for (int j = 0; j < nb; j++) if (seg_hits(g.p[s], g.p[s + 1], &b[j])) { bad++; goto next; }
        }
    next:;
    }
    return bad;
}
static int er_crossings(SchemaView* v, int* routed) { return er_crossings_all(v, routed, false); }

// DS4: uno schema da righe "tabella genitore1 genitore2 ...", Arrange in ER e in UML, poi conti
static void ds4_schema(const char* db, const char* const* spec, int n) {
    char q[600];
    snprintf(q, sizeof q, "CREATE DATABASE %s", db); run(q);
    snprintf(q, sizeof q, "USE %s", db); run(q);
    for (int i = 0; i < n; i++) {
        char w[8][40]; int nw = 0;
        for (const char* c = spec[i]; *c && nw < 8; ) {
            int l = 0;
            while (*c && *c != ' ' && l < 39) w[nw][l++] = *c++;
            w[nw++][l] = 0;
            while (*c == ' ') c++;
        }
        int o = snprintf(q, sizeof q, "CREATE TABLE %s (id INT PRIMARY KEY, nome VARCHAR(40)", w[0]);
        for (int j = 1; j < nw; j++) o += snprintf(q + o, sizeof q - (size_t)o, ", f%d INT", j);
        for (int j = 1; j < nw; j++) o += snprintf(q + o, sizeof q - (size_t)o, ", FOREIGN KEY (f%d) REFERENCES %s(id)", j, w[j]);
        snprintf(q + o, sizeof q - (size_t)o, ")");
        run(q);
    }
    SchemaView* v = schema_view_create((PlatformWindow*)1);
    schema_view_set_data_dir(v, "sv_view_test");
    schema_view_show_db(v, db, NULL);
    schema_view_sync(v);
    Rect area = { 0, 0, 1600, 900 };
    schema_view_draw(v, area);
    for (int pass = 0; pass < 2; pass++) {
        const char* nm = pass ? "UML" : "ER";
        v->notation = pass ? NOT_UML : NOT_ER;
        v->sizes_dirty = true;
        schema_view_draw(v, area);
        sm_auto_layout(&v->m, true, GAP_X(v), GAP_Y(v));
        for (int k = 0; k < v->m.nr; k++) v->rc[k].ok = 0;
        int frames = 0;
        do { schema_view_draw(v, area); } while (schema_view_tick(v, platform_time_ms()) && ++frames < 2000);
        int routed = 0, hits = er_crossings_all(v, &routed, true);
        double ms = frame_ms(v, area, 10);
        printf("  %s %s: %d tables, %d relations, %d routed, %.2f ms a frame\n", db, nm, v->m.nt, v->m.nr, routed, ms);
        CHECK(box_overlaps(v) == 0, "%s %s: no block overlaps another (%d)", db, nm, box_overlaps(v));
        CHECK(hits == 0, "%s %s: no line passes over a table (%d do)", db, nm, hits);
        CHECK(ms < 16, "%s %s: a frame stays under 16 ms (%.2f)", db, nm, ms);
    }
    schema_view_destroy(v);
}

int main(void) {
    check_er_route();
    test_enter_tmpdir();
    if (system("rm -rf sv_view_test && mkdir -p sv_view_test") != 0) return 1;
    if (!db_init("sv_view_test")) return 1;
    run("CREATE DATABASE big");
    run("USE big");
    const int N = 300;
    for (int i = 0; i < N; i++) {
        char q[400];
        if (i == 0) snprintf(q, sizeof q, "CREATE TABLE t%03d (id INT PRIMARY KEY, nome VARCHAR(40), descr VARCHAR(80))", i);
        else snprintf(q, sizeof q, "CREATE TABLE t%03d (id INT PRIMARY KEY, nome VARCHAR(40), a INT, b INT, "
                      "FOREIGN KEY (a) REFERENCES t%03d(id), FOREIGN KEY (b) REFERENCES t%03d(id))", i, (i - 1) / 2, i / 3);
        run(q);
    }
    run("CREATE TABLE capo (id INT PRIMARY KEY, sopra INT, FOREIGN KEY (sopra) REFERENCES capo(id))");          // anello
    run("CREATE TABLE ponte (x INT, y INT, PRIMARY KEY (x, y), FOREIGN KEY (x) REFERENCES t001(id), "
        "FOREIGN KEY (y) REFERENCES t002(id))");                                                               // collegamento

    SchemaView* v = schema_view_create((PlatformWindow*)1);
    schema_view_set_data_dir(v, "sv_view_test");
    schema_view_show_db(v, "big", NULL);
    schema_view_sync(v);
    Rect area = { 0, 0, 1600, 900 };
    schema_view_draw(v, area);
    CHECK(v->loaded && v->m.nt == N + 2, "schema loaded (%d tables)", v->m.nt);
    CHECK(v->notation == NOT_ER && v->ri != NULL, "ER is the default notation");

    // ── forma dei percorsi, nel layout automatico ──
    CHECK(check_shapes(v) == 0, "ER relationship lines are orthogonal and start on an entity side");
    {
        int routed = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int k = 0; k < v->m.nr; k++) v->rc[k].ok = 0;
        int bad = er_crossings(v, &routed);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        // shortcut: il layout di prova è fitto e lontano dai genitori, metà basta; con Arrange a strati (DS3/DS4) si pretendono tutte
        CHECK(routed * 2 >= v->m.nr, "the router finds a path for at least half of the relations (%d/%d)", routed, v->m.nr);
        CHECK(bad == 0, "no routed line passes over a table (%d do)", bad);
        printf("  routing %d relations: %.0f ms\n", v->m.nr, ms);
        // budget per fotogramma: un disegno non rifà tutti i percorsi, quelli rimandati arrivano dopo
        for (int k = 0; k < v->m.nr; k++) v->rc[k].ok = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        schema_view_draw(v, area);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        CHECK(ms < 150 && schema_view_tick(v, platform_time_ms()), "a frame routes within its budget and asks for more frames (%.0f ms)", ms);
        int frames = 1;
        while (schema_view_tick(v, platform_time_ms()) && frames < 5000) { schema_view_draw(v, area); frames++; }
        CHECK(frames < 5000, "the deferred routes all arrive (%d frames)", frames);
    }

    // ── continuità: t001 (figlia di t000 due volte, genitore di molte) spostata a pixel in ogni direzione ──
    int c = -1;
    for (int i = 0; i < v->m.nt; i++) if (!strcmp(v->m.t[i].name, "t001")) c = i;
    CHECK(c >= 0, "t001 found");
    if (c >= 0) {
        int sw = 0;
        float w = 0;
        w = fmaxf(w, sweep(v, c, 1, 0, 700, &sw));
        w = fmaxf(w, sweep(v, c, 0, 1, 500, &sw));
        w = fmaxf(w, sweep(v, c, -1, 0, 1400, &sw));
        w = fmaxf(w, sweep(v, c, 0, -1, 1000, &sw));
        w = fmaxf(w, sweep(v, c, 1, 1, 600, &sw));
        CHECK(w <= 8.0f, "dragging a table one pixel moves no line point by more than 8 px (max %.1f)", w);
        CHECK(check_shapes(v) == 0, "lines stay orthogonal after the drag");
        int long_sw = sw;
        // avanti e indietro di un pixel per 200 volte in ogni punto di un tratto: l'isteresi tiene il percorso
        int flip = 0;
        for (int s = 0; s < 120; s++) {
            int before = flip;
            for (int j = 0; j < 100; j++) sweep(v, c, (j & 1) ? -1 : 1, 0, 1, &flip);
            if (flip - before > 2) { CHECK(false, "route flips while a table shakes by one pixel (%d changes)", flip - before); break; }
            sweep(v, c, -3, 0, 1, &flip);
        }
        printf("  drag: max step %.1f px, %d route changes over 4200 px\n", w, long_sw);
    }

    // ── costo di un frame (vista adattata, tutte le 302 tabelle visibili) ──
    schema_view_draw(v, area);
    n_fill = n_poly = 0;
    poly_ok = true;
    double ms = frame_ms(v, area, 10);
    long fill = n_fill / 10, poly = n_poly / 10;
    printf("  frame with polygons from the platform: %.2f ms, %ld rects, %ld polygons\n", ms, fill, poly);
    CHECK(fill < 6000, "a frame with %d tables draws few rects (%ld)", N, fill);
    n_fill = n_poly = 0;
    poly_ok = false;                                     // Windows: i rombi passano dal rasterizzatore
    ms = frame_ms(v, area, 10);
    fill = n_fill / 10;
    printf("  frame without platform polygons: %.2f ms, %ld rects\n", ms, fill);
    CHECK(fill < 60000, "a frame without platform polygons stays under 60k rects (%ld; before the fix 238k)", fill);

    // ── UML: tratti ortogonali dalla riga della colonna FK alla riga della colonna riferita ──
    v->notation = NOT_UML;
    v->sizes_dirty = true;
    schema_view_draw(v, area);
    CHECK(check_shapes(v) == 0, "UML relationship lines are orthogonal and start on a class side");
    int rows_bad = 0;
    for (int k = 0; k < v->m.nr; k++) {
        const SmRel* rl = &v->m.r[k];
        if (rl->child == rl->parent) continue;
        RelGeo g;
        rel_geo(v, k, &g);
        bool ok = sm_col(&v->m.t[rl->child], rl->cols[0]) >= 0 && sm_col(&v->m.t[rl->parent], rl->pcols[0]) >= 0
                  && near(g.p[0][1], col_y(v, rl->child, rl->cols[0])) && near(g.p[g.n - 1][1], col_y(v, rl->parent, rl->pcols[0]))
                  && g.p[0][1] > v->m.t[rl->child].y + U_HEAD && !isnan(g.mx) && !isnan(g.my);
        if (!ok && rows_bad++ < 3) printf("  %s -> %s: UML end not on the key row\n", v->m.t[rl->child].name, v->m.t[rl->parent].name);
    }
    CHECK(rows_bad == 0, "UML lines leave from the FK column row and reach the referenced column row");
    if (c >= 0) {
        int sw = 0;
        float w = fmaxf(sweep(v, c, 1, 0, 700, &sw), sweep(v, c, 0, 1, 500, &sw));
        w = fmaxf(w, sweep(v, c, -1, 0, 1400, &sw));
        CHECK(w <= 8.0f, "UML: dragging a table one pixel moves no line point by more than 8 px (max %.1f)", w);
        CHECK(check_shapes(v) == 0, "UML lines stay orthogonal after the drag");
    }
    ms = frame_ms(v, area, 10);
    printf("  UML frame: %.2f ms\n", ms);

    // l'icona dei database (Designer, albero) e il logo seguono l'accento del tema
    theme_set_accent(true, (Color){245, 120, 20, 255});
    CHECK(TH_ICON_DB.r == 245 && TH_ICON_DB.g == 120 && TH_ICON_DB.b == 20, "db icon follows a custom accent");
    theme_set_accent(false, (Color){0, 0, 0, 255});
    CHECK(theme_count() == 16, "16 themes (%d)", theme_count());
    for (int i = 0; i < theme_count(); i++) {
        theme_apply(i);
        const char* nm = theme_get(i)->name;
        CHECK(!memcmp(&TH_ICON_DB, &TH_ACCENT, sizeof(Color)), "db icon = accent in theme %s", nm);
        CHECK(theme_find(nm) == i, "theme %s found by name", nm);
        // contrasto WCAG: testo 7:1, testo secondario 4.5:1, testo sui bottoni d'accento 3:1
        CHECK(contrast(TH_TEXT, TH_BG) >= 7, "%s: text contrast %.1f", nm, contrast(TH_TEXT, TH_BG));
        CHECK(contrast(TH_TEXT_MUTED, TH_BG) >= 4.5, "%s: muted text contrast %.1f", nm, contrast(TH_TEXT_MUTED, TH_BG));
        CHECK(contrast(TH_ON_ACCENT, TH_ACCENT) >= 3, "%s: on-accent contrast %.1f", nm, contrast(TH_ON_ACCENT, TH_ACCENT));
    }
    int dark = 0;
    for (int i = 0; i < theme_count(); i++) {   // menu: scuri a sinistra, chiari a destra, nessun buco
        int col, pos = theme_menu_slot(i, &col);
        dark += !theme_get(i)->light;
        CHECK(col == theme_get(i)->light && theme_menu_at(col, pos) == i, "%s in the %s column, row %d",
              theme_get(i)->name, col ? "light" : "dark", pos);
    }
    CHECK(theme_menu_at(0, dark) == -1 && theme_menu_at(1, theme_count() - dark) == -1, "columns end after the last theme");
    CHECK(theme_menu_rows() == (dark > theme_count() - dark ? dark : theme_count() - dark), "menu rows = longest column");
    theme_apply(0);
    uint32_t src[2] = { 0xff38bdf8u, 0x80c0c0c0u }, out[2];       // il blu del logo e un argento semitrasparente
    theme_tint_logo(src, out, 2, (Color){56, 189, 248, 255});
    CHECK(out[0] == src[0] && out[1] == src[1], "Sky accent leaves the logo as it is (%08x)", out[0]);
    theme_tint_logo(src, out, 2, (Color){245, 120, 20, 255});
    int r = out[0] >> 16 & 255, b = out[0] & 255;
    CHECK(r > 200 && b < 80 && (out[0] >> 24) == 0xff, "orange accent turns the blue orange (%08x)", out[0]);
    CHECK(out[1] == src[1], "silver and alpha stay (%08x)", out[1]);

    {   // ponte: un tratto orizzontale che passa sopra un tratto verticale di un altro percorso fa un salto
        v->notation = NOT_ER;
        for (int k = 0; k < v->m.nr; k++) v->rc[k].ok = 0;
        float z = v->zoom, x0 = v->pan_x + 100 / z, x1 = v->pan_x + 900 / z, y = v->pan_y + 300 / z;
        long before = n_fill + n_poly;
        er_bridged(v, 0, x0, y, x1, 1, TH_TEXT);
        long plain = n_fill + n_poly - before;
        ErCache* o = &v->rc[1];
        o->ok = 1; o->n = 2;
        o->q[0][0] = o->q[1][0] = (x0 + x1) / 2; o->q[0][1] = y - 200; o->q[1][1] = y + 200;
        before = n_fill + n_poly;
        er_bridged(v, 0, x0, y, x1, 1, TH_TEXT);
        long jump = n_fill + n_poly - before;
        CHECK(plain > 0 && jump == plain * 6, "a crossing line gets a bridge: 2 pieces and a 4-piece arc (%ld vs %ld)", jump, plain);
        o->q[0][1] = y + 1; o->q[1][1] = y + 200;   // il tratto verticale finisce sulla linea: niente salto
        before = n_fill + n_poly;
        er_bridged(v, 0, x0, y, x1, 1, TH_TEXT);
        CHECK(n_fill + n_poly - before == plain, "a segment that only touches the line gets no bridge");
    }
    // ── DS3: Arrange a strati senza sovrapposizioni, in ER e in UML ──
    for (int pass = 0; pass < 2; pass++) {
        v->notation = pass ? NOT_UML : NOT_ER;
        v->sizes_dirty = true;
        schema_view_draw(v, area);
        sm_auto_layout(&v->m, true, GAP_X(v), GAP_Y(v));
        schema_view_draw(v, area);
        CHECK(box_overlaps(v) == 0, "%s Arrange: no block overlaps another (%d)", pass ? "UML" : "ER", box_overlaps(v));
        CHECK(parents_right(v) == 0, "%s Arrange: parents sit left of their children (%d)", pass ? "UML" : "ER", parents_right(v));
    }
    v->notation = NOT_ER; v->sizes_dirty = true;   // UML -> ER: misure più grandi, stesse posizioni
    schema_view_draw(v, area);
    CHECK(box_overlaps(v) == 0, "switching UML to ER leaves no overlaps (%d)", box_overlaps(v));
    {
        SmTable *ta = &v->m.t[0], *tb = &v->m.t[1];
        tb->x = ta->x; tb->y = ta->y;
        sm_resolve_overlaps(&v->m, 1, 20);
        CHECK(tb->x == ta->x && box_overlaps(v) == 0 && ta->y > tb->y, "a table dropped on another pushes the one below down");
    }
    schema_view_destroy(v);

    // ── DS4: schemi da 12 a 50 tabelle ──
    static const char* const wp[] = {   // WordPress con le chiavi che il codice sottintende
        "wp_users", "wp_usermeta wp_users", "wp_posts wp_users", "wp_postmeta wp_posts",
        "wp_comments wp_posts wp_users", "wp_commentmeta wp_comments", "wp_terms", "wp_termmeta wp_terms",
        "wp_term_taxonomy wp_terms", "wp_term_relationships wp_posts wp_term_taxonomy", "wp_options", "wp_links wp_users" };
    static const char* const mg[] = {   // un pezzo di Magento 2
        "store_website", "store_group store_website", "store store_group store_website", "directory_country",
        "eav_entity_type", "eav_attribute eav_entity_type", "eav_attribute_set eav_entity_type",
        "eav_attribute_group eav_attribute_set", "eav_entity_attribute eav_attribute eav_attribute_group",
        "eav_attribute_option eav_attribute", "customer_group", "customer_entity store_website store customer_group",
        "customer_address_entity customer_entity directory_country", "customer_entity_varchar customer_entity eav_attribute",
        "catalog_category_entity eav_attribute_set", "catalog_category_entity_varchar catalog_category_entity eav_attribute store",
        "catalog_product_entity eav_attribute_set", "catalog_product_entity_int catalog_product_entity eav_attribute store",
        "catalog_product_entity_varchar catalog_product_entity eav_attribute store",
        "catalog_product_entity_decimal catalog_product_entity eav_attribute store",
        "catalog_product_entity_text catalog_product_entity eav_attribute store",
        "catalog_product_entity_datetime catalog_product_entity eav_attribute store",
        "catalog_category_product catalog_category_entity catalog_product_entity",
        "catalog_product_website catalog_product_entity store_website", "catalog_product_link catalog_product_entity",
        "cataloginventory_stock store_website", "cataloginventory_stock_item catalog_product_entity cataloginventory_stock",
        "quote store customer_entity", "quote_address quote customer_address_entity", "quote_item quote catalog_product_entity store",
        "quote_payment quote", "sales_order store customer_entity quote", "sales_order_address sales_order customer_address_entity",
        "sales_order_item sales_order catalog_product_entity store", "sales_order_payment sales_order",
        "sales_order_status_history sales_order", "sales_invoice sales_order store", "sales_invoice_item sales_invoice",
        "sales_shipment sales_order store customer_entity", "sales_shipment_item sales_shipment", "sales_creditmemo sales_order store",
        "cms_page", "cms_page_store cms_page store", "cms_block", "cms_block_store cms_block store" };
    ds4_schema("wp", wp, (int)(sizeof wp / sizeof *wp));
    ds4_schema("magento", mg, (int)(sizeof mg / sizeof *mg));
    {
        static char buf[60][40];
        const char* sp[60];
        snprintf(buf[0], sizeof buf[0], "centro");
        for (int i = 1; i < 40; i++) snprintf(buf[i], sizeof buf[i], "s%02d centro", i);   // stella: 39 figlie dello stesso genitore
        snprintf(buf[40], sizeof buf[40], "fatti s01 s02 s03 s04 s05 s06");
        for (int i = 0; i < 41; i++) sp[i] = buf[i];
        ds4_schema("stella", sp, 41);
        snprintf(buf[0], sizeof buf[0], "c00");
        for (int i = 1; i < 50; i++) snprintf(buf[i], sizeof buf[i], "c%02d c%02d", i, i - 1);   // catena
        for (int i = 0; i < 50; i++) sp[i] = buf[i];
        ds4_schema("catena", sp, 50);
    }
    db_shutdown();
    if (system("rm -rf sv_view_test")) {}
    return test_summary("schema_view");
}
