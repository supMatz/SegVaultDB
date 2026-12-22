/*
SCOPO: test della piattaforma X11 (src/platform/xlib.c) senza mostrare la finestra:
       - testo dal metodo di input: è, ñ, ő col tasto morto (dead_doubleacute + o) arrivano come EVT_CHAR
         con il codepoint giusto (non byte Latin-1);
       - scala dell'interfaccia: a 200 % le misure restano logiche (stessa larghezza di 100 % ±1 px) e il
         testo viene disegnato a dimensione doppia (pixel fisici), mouse e resize tornano logici.
       Senza display X (CI) il test si salta.
*/
#include "../src/platform/xlib.c"
#include <X11/XKBlib.h>

static int g_fail = 0, g_pass = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// stato dei modificatori per ottenere il keysym `ks` dal suo keycode (livello 1-4 del gruppo 1)
static bool key_for(Display* d, KeySym ks, KeyCode* kc, unsigned* state) {
    *kc = XKeysymToKeycode(d, ks);
    if (!*kc) return false;
    unsigned l3 = 0;
    KeyCode l3kc = XKeysymToKeycode(d, XK_ISO_Level3_Shift);
    XModifierKeymap* mm = XGetModifierMapping(d);
    for (int m = 0; m < 8 && l3kc; m++)
        for (int k = 0; k < mm->max_keypermod; k++)
            if (mm->modifiermap[m * mm->max_keypermod + k] == l3kc) l3 = 1u << m;
    XFreeModifiermap(mm);
    unsigned try_states[4] = {0, ShiftMask, l3, l3 | ShiftMask};
    for (int i = 0; i < 4; i++) {
        if (i >= 2 && !l3) break;
        if (XkbKeycodeToKeysym(d, *kc, 0, i) == ks) { *state = try_states[i]; return true; }
    }
    return false;
}

static void send_key(PlatformWindow* w, KeyCode kc, unsigned state) {
    XEvent e;
    memset(&e, 0, sizeof(e));
    e.xkey.type = KeyPress;
    e.xkey.display = w->display;
    e.xkey.window = w->window;
    e.xkey.root = RootWindow(w->display, w->screen);
    e.xkey.subwindow = None;
    e.xkey.time = CurrentTime;
    e.xkey.same_screen = True;
    e.xkey.keycode = kc;
    e.xkey.state = state;
    XSendEvent(w->display, w->window, True, KeyPressMask, &e);
    e.xkey.type = KeyRelease;
    XSendEvent(w->display, w->window, True, KeyReleaseMask, &e);
    XSync(w->display, False);
}

// raccoglie i caratteri arrivati (al massimo n)
static int collect(PlatformWindow* w, uint32_t* out, int n) {
    int k = 0;
    sEvent ev;
    for (int tries = 0; tries < 20; tries++) {
        XSync(w->display, False);
        while (platform_poll_event(w, &ev))
            if (ev.type == EVT_CHAR && k < n) out[k++] = ev.character;
        if (k >= n) break;
        usleep(5000);
    }
    return k;
}

static void test_input(PlatformWindow* w) {
    CHECK(w->xic != NULL, "no input context (XIM) created");
    struct { const char* what; KeySym seq[2]; int nseq; uint32_t want; } cases[] = {
        { "egrave",            { XK_egrave }, 1, 0x00e8 },
        { "ntilde",            { XK_ntilde }, 1, 0x00f1 },
        { "dead_doubleacute o", { XK_dead_doubleacute, XK_o }, 2, 0x0151 },
        { "dead_acute e",      { XK_dead_acute, XK_e }, 2, 0x00e9 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        KeyCode kc[2]; unsigned st[2]; bool ok = true;
        for (int j = 0; j < cases[i].nseq; j++) ok = ok && key_for(w->display, cases[i].seq[j], &kc[j], &st[j]);
        if (!ok) { printf("  skip %s (not in this keyboard layout)\n", cases[i].what); continue; }
        for (int j = 0; j < cases[i].nseq; j++) send_key(w, kc[j], st[j]);
        uint32_t got[4] = {0};
        int n = collect(w, got, 1);
        CHECK(n == 1 && got[0] == cases[i].want, "%s: got %d chars, U+%04X (want U+%04X)", cases[i].what, n,
              n ? got[0] : 0, cases[i].want);
        uint32_t extra[4];
        CHECK(collect(w, extra, 4) == 0, "%s: unexpected extra characters", cases[i].what);
    }
    // testo composto lungo (CJK da un IME): la coda consegna ogni codepoint come EVT_CHAR, in ordine
    const char* cjk = "\xe6\xbc\xa2\xe5\xad\x97 ok";     // 漢字 ok
    w->npending = utf8_to_cps(cjk, (int)strlen(cjk), w->pending, 64);
    w->pending_pos = 0;
    uint32_t got[8] = {0};
    int n = collect(w, got, 5);
    CHECK(n == 5 && got[0] == 0x6f22 && got[1] == 0x5b57 && got[2] == ' ' && got[3] == 'o' && got[4] == 'k',
          "queued IME text: %d chars", n);
    // UTF-8 non valido: saltato, mai byte singoli Latin-1
    uint32_t cps[8];
    CHECK(utf8_to_cps("a\xff\xc3(b", 5, cps, 8) == 3 && cps[0] == 'a' && cps[1] == '(' && cps[2] == 'b',
          "invalid UTF-8 skipped");
}

static void test_scale(PlatformWindow* w) {
    const char* txt = "SELECT name FROM users";
    platform_set_ui_scale(w, 1.0f);
    sEvent ev; while (platform_poll_event(w, &ev)) {}
    int w1 = platform_measure_text_ex(w, txt, -1, 13, FONT_UI);
    int h1 = platform_text_height(w, 13, FONT_UI);
    platform_set_ui_scale(w, 2.0f);
    CHECK(platform_ui_scale(w) == 2.0f, "scale not applied");
    bool resized = false;
    for (int i = 0; i < 20 && !resized; i++) {
        XSync(w->display, False);
        while (platform_poll_event(w, &ev)) if (ev.type == EVT_RESIZE) resized = true;
        if (!resized) usleep(5000);
    }
    CHECK(resized, "no EVT_RESIZE after the scale change");
    int w2 = platform_measure_text_ex(w, txt, -1, 13, FONT_UI);
    int h2 = platform_text_height(w, 13, FONT_UI);
    CHECK(abs(w2 - w1) <= 2 && abs(h2 - h1) <= 1, "logical metrics changed: %d/%d -> %d/%d", w1, h1, w2, h2);
    // il font fisico è a 26 px: la larghezza fisica è il doppio della logica (testo nitido, non ingrandito)
    XftFont* f = get_font(w, SC(w, 13), FONT_UI);
    XGlyphInfo ext;
    XftTextExtentsUtf8(w->display, f, (const FcChar8*)txt, (int)strlen(txt), &ext);
    CHECK(abs(ext.xOff - 2 * w2) <= 3, "physical width %d is not 2 x %d", ext.xOff, w2);
    // un rettangolo logico 10x10 a (5,5) copre 20x20 pixel fisici da (10,10)
    platform_clear(w, (Color){0, 0, 0, 255});
    platform_fill_rect(w, (Rect){5, 5, 10, 10}, (Color){255, 255, 255, 255});
    XImage* img = XGetImage(w->display, w->backbuf, 0, 0, 40, 40, AllPlanes, ZPixmap);
    CHECK(img != NULL, "XGetImage");
    if (img) {
        unsigned long white = XGetPixel(img, 10, 10), in2 = XGetPixel(img, 29, 29);
        unsigned long out1 = XGetPixel(img, 9, 9), out2 = XGetPixel(img, 30, 30);
        CHECK(white == in2 && white != out1 && out1 == out2, "scaled rect covers the wrong pixels");
        XDestroyImage(img);
    }
    // lettura dei pixel in coordinate logiche
    uint32_t px[4];
    CHECK(platform_read_pixels(w, (Rect){4, 5, 2, 2}, px) && px[0] == 0 && (px[1] & 0xffffff) == 0xffffff,
          "read_pixels in logical units");
    // il mouse torna in pixel logici
    XEvent e; memset(&e, 0, sizeof(e));
    e.xbutton.type = ButtonPress; e.xbutton.display = w->display; e.xbutton.window = w->window;
    e.xbutton.x = 200; e.xbutton.y = 100; e.xbutton.button = Button1; e.xbutton.same_screen = True;
    XSendEvent(w->display, w->window, True, ButtonPressMask, &e);
    bool got = false;
    for (int i = 0; i < 20 && !got; i++) {
        XSync(w->display, False);
        while (platform_poll_event(w, &ev))
            if (ev.type == EVT_MOUSE_DOWN) { got = true; CHECK(ev.mouse_x == 100 && ev.mouse_y == 50, "mouse %d,%d", ev.mouse_x, ev.mouse_y); }
        if (!got) usleep(5000);
    }
    CHECK(got, "no mouse event");
    platform_set_ui_scale(w, 1.0f);
}

// poligono con antialiasing via XRender (rombi del Designer): pieno dentro, vuoto fuori, bordo sfumato
static void test_polygon(PlatformWindow* w) {
    platform_clear(w, (Color){0, 0, 0, 255});
    const float xy[] = { 20, 4, 36, 20, 20, 36, 4, 20 };          // rombo centrato in (20,20)
    CHECK(platform_fill_polygon(w, xy, 4, (Color){255, 255, 255, 255}), "polygon not drawn by XRender");
    uint32_t px[40 * 40];
    CHECK(platform_read_pixels(w, (Rect){0, 0, 40, 40}, px), "read_pixels");
    unsigned in = px[20 * 40 + 20] & 0xff, out = px[5 * 40 + 5] & 0xff, out2 = px[35 * 40 + 35] & 0xff;
    int partial = 0;
    for (int i = 0; i < 40 * 40; i++) { unsigned g = px[i] & 0xff; if (g > 20 && g < 235) partial++; }
    CHECK(in == 255 && out == 0 && out2 == 0, "diamond pixels: inside %u, outside %u %u", in, out, out2);
    CHECK(partial > 10, "diamond edges are not antialiased (%d partial pixels)", partial);
    // semitrasparente sopra il nero: circa metà
    platform_clear(w, (Color){0, 0, 0, 255});
    platform_fill_polygon(w, xy, 4, (Color){255, 255, 255, 128});
    CHECK(platform_read_pixels(w, (Rect){20, 20, 1, 1}, px) && abs((int)(px[0] & 0xff) - 128) <= 3, "alpha polygon %u", px[0] & 0xff);
}

// FILE_DIALOG_FOLDER: un finto zenity nel PATH riceve --directory e la cartella scelta torna al chiamante
static void test_folder_dialog(void) {
    char dir[] = "/tmp/sv_fdlg_XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0, "mkdtemp"); return; }
    char prog[300], log[300], out[512];
    snprintf(prog, sizeof(prog), "%s/zenity", dir);
    snprintf(log, sizeof(log), "%s/args", dir);
    FILE* f = fopen(prog, "w");
    fprintf(f, "#!/bin/sh\necho \"$@\" > %s\necho /srv/www/site\n", log);
    fclose(f);
    chmod(prog, 0755);
    char* old_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
    unsetenv("XDG_CURRENT_DESKTOP");
    setenv("PATH", dir, 1);
    int r = platform_file_dialog(NULL, FILE_DIALOG_FOLDER, "Pick", "SQL|*.sql", dir, out, sizeof(out));
    CHECK(r == 1 && strcmp(out, "/srv/www/site") == 0, "folder dialog: r=%d out='%s'", r, out);
    char args[1024] = "";
    f = fopen(log, "r");
    if (f) { if (!fgets(args, sizeof(args), f)) args[0] = '\0'; fclose(f); }
    CHECK(strstr(args, "--directory") && strstr(args, "--title=Pick") && !strstr(args, "--file-filter"),
          "zenity args: %s", args);
    unlink(log); unlink(prog);
    r = platform_file_dialog(NULL, FILE_DIALOG_FOLDER, NULL, NULL, NULL, out, sizeof(out));
    CHECK(r == -1, "no chooser in PATH should give -1, got %d", r);
    rmdir(dir);
    if (old_path) { setenv("PATH", old_path, 1); free(old_path); }
}

// finestra d'errore (Q4): a capo all'ultimo spazio che ci sta; un percorso senza spazi si spezza a un carattere
// UTF-8 intero; mai una riga vuota che bloccherebbe il ciclo
static void test_error_wrap(PlatformWindow* w) {
    const char* s = "Cannot open the data directory /home/someone/a/very/long/path/that/never/ends/here";
    int n = wrap_len(w, s, 200);
    CHECK(n > 0 && s[n] == ' ' && platform_measure_text_ex(w, s, n, 14, FONT_UI) <= 200, "wrap at space: %d", n);
    const char* p = "/\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8\xc3\xa8";
    n = wrap_len(w, p, 40);
    CHECK(n > 0 && n < (int)strlen(p) && ((unsigned char)p[n] & 0xC0) != 0x80, "wrap inside a word: %d", n);
    CHECK(wrap_len(w, "\xc3\xa8xyz", 1) == 2, "a too narrow box still takes one character");
    CHECK(wrap_len(w, "short\nnext", 500) == 5, "newline ends the line");
}

// Q3: un nodo tiene il suo id (l'oggetto del lettore) quando ne compare un altro prima di lui o ne sparisce uno
static void ax_frame(const char** names, int n) {
    for (int k = 0; k < n; k++) platform_a11y_node(NULL, names[k][0] == '#' ? A11Y_LABEL : A11Y_BUTTON, names[k], NULL,
                                                   (Rect){0, k * 20, 50, 20}, !strcmp(names[k], "B") ? A11Y_FOCUSED : 0);
    ax_swap();
}

static int ax_id_of(const char* name) {
    for (int k = 0; k < g_axf.pub.count; k++) if (!strcmp(ax_str(&g_axf.pub, g_axf.pub.n[k].name), name)) return g_axf.pub.n[k].id;
    return -1;
}

static void test_a11y_ids(void) {
    g_axf.on = true;
    ax_frame((const char*[]){ "A", "#x", "B" }, 3);
    int a = ax_id_of("A"), b = ax_id_of("B"), x = ax_id_of("#x");
    CHECK(a > 0 && b > 0 && x > 0 && a != b && b != x && g_axf.focus == b, "ids %d %d %d, focus %d", a, x, b, g_axf.focus);
    ax_frame((const char*[]){ "#new", "A", "B" }, 3);           // una etichetta prima, #x sparita
    int nw = ax_id_of("#new");
    CHECK(ax_id_of("A") == a && ax_id_of("B") == b, "ids moved: A %d->%d, B %d->%d", a, ax_id_of("A"), b, ax_id_of("B"));
    CHECK(nw > 0 && nw != a && nw != b && nw != x, "new node id %d", nw);
    CHECK(!ax_node(x) && ax_node(b) && !strcmp(ax_str(&g_axf.pub, ax_node(b)->name), "B"), "lookup by id");
    CHECK(ax_index(b) == 2 && ax_obj(2) == b && g_axf.focus == b, "index of B %d, focus %d", ax_index(b), g_axf.focus);
    ax_frame((const char*[]){ "B", "A" }, 2);                   // ordine cambiato: uno dei due resta, l'altro è nuovo
    CHECK((ax_id_of("B") == b) != (ax_id_of("A") == a), "swap: A %d B %d", ax_id_of("A"), ax_id_of("B"));
    g_axf.on = false;
}

// Q3: il lettore scrive in un campo di testo: clic al centro per il fuoco, poi un EVT_CHAR con tutto il testo
static void test_a11y_set_text(void) {
    g_axf.on = true;
    platform_a11y_node(NULL, A11Y_BUTTON, "Run", NULL, (Rect){0, 0, 40, 20}, 0);
    platform_a11y_node(NULL, A11Y_TEXT, "Query", "old", (Rect){10, 30, 100, 40}, 0);
    ax_swap();
    int btn = ax_obj(0), txt = ax_obj(1);
    CHECK(!ax_set_text(btn, "x") && !ax_pending(), "a button takes no text");
    CHECK(ax_set_text(txt, "SELECT '\xc3\xa8'"), "the text node takes the value");
    sEvent e; static const sEventType want[3] = { EVT_MOUSE_MOVE, EVT_MOUSE_DOWN, EVT_MOUSE_UP };
    for (int k = 0; k < 3; k++)
        CHECK(ax_pop_event(&e) && e.type == want[k] && e.mouse_x == 60 && e.mouse_y == 50 && !e.text, "click event %d: type %d at %d,%d", k, e.type, e.mouse_x, e.mouse_y);
    CHECK(ax_pop_event(&e) && e.type == EVT_CHAR && !e.character && e.text && !strcmp(e.text, "SELECT '\xc3\xa8'"), "then the whole text in one EVT_CHAR");
    CHECK(!ax_pop_event(&e) && !g_axf.given, "the delivered text is freed at the next poll");
    ax_click(btn); ax_click(btn);                                     // 6 posti su 7 presi: non c'è spazio per clic e testo
    CHECK(!ax_set_text(txt, "y"), "a full queue refuses the text instead of cutting the click");
    while (ax_pop_event(&e)) {}
    g_axf.on = false;
}

// Q3: le righe disegnate dentro un albero o una tabella ne sono figlie, il resto sta sotto la finestra
static void test_a11y_tree(void) {
    g_axf.on = true;
    platform_a11y_node(NULL, A11Y_BUTTON, "Run", NULL, (Rect){0, 0, 40, 20}, 0);
    platform_a11y_node(NULL, A11Y_TREE, "Schema", NULL, (Rect){0, 30, 100, 200}, 0);
    platform_a11y_node(NULL, A11Y_LABEL, "db1", NULL, (Rect){4, 34, 60, 16}, 0);
    platform_a11y_node(NULL, A11Y_LABEL, "db2", NULL, (Rect){4, 54, 60, 16}, 0);
    platform_a11y_node(NULL, A11Y_TABLE, "Result", NULL, (Rect){120, 30, 200, 200}, 0);
    platform_a11y_node(NULL, A11Y_LABEL, "cell", NULL, (Rect){124, 34, 60, 16}, 0);
    platform_a11y_node(NULL, A11Y_LABEL, "status", NULL, (Rect){0, 240, 300, 16}, 0);
    ax_swap();
    int run = ax_obj(0), tree = ax_obj(1), db1 = ax_obj(2), db2 = ax_obj(3), tab = ax_obj(4), cell = ax_obj(5), st = ax_obj(6);
    CHECK(ax_nchild(0) == 4 && ax_child(0, 0) == run && ax_child(0, 1) == tree && ax_child(0, 2) == tab && ax_child(0, 3) == st,
          "window children %d", ax_nchild(0));
    CHECK(ax_nchild(tree) == 2 && ax_child(tree, 1) == db2 && ax_child(tree, 2) == -1, "tree children %d", ax_nchild(tree));
    CHECK(ax_parent(db2) == tree && ax_index_in_parent(db2) == 1 && ax_parent(cell) == tab && ax_parent(st) == 0
          && ax_index_in_parent(st) == 3, "parents %d %d %d", ax_parent(db2), ax_parent(cell), ax_parent(st));
    CHECK(ax_nchild(db1) == 0 && ax_nchild(run) == 0 && ax_nchild(tab) == 1 && ax_nchild(9999) == 0, "leaves have no children");
    platform_a11y_node(NULL, A11Y_TABLE, "Grid", NULL, (Rect){0, 0, 300, 300}, 0);
    platform_a11y_node(NULL, A11Y_LABEL, "c1", NULL, (Rect){4, 4, 60, 16}, 0);
    platform_a11y_node(NULL, A11Y_TABLE, NULL, NULL, (Rect){0, 0, 300, 300}, A11Y_END);
    platform_a11y_node(NULL, A11Y_MENU_ITEM, "Copy", NULL, (Rect){10, 10, 80, 20}, 0);   // menu sopra la griglia
    ax_swap();
    CHECK(g_axf.pub.count == 3 && ax_parent(ax_obj(1)) == ax_obj(0) && ax_parent(ax_obj(2)) == 0,
          "after A11Y_END the menu is a window child (%d nodes)", g_axf.pub.count);
    g_axf.on = false;
}

int main(void) {
    test_folder_dialog();
    test_a11y_tree();
    test_a11y_ids();
    test_a11y_set_text();
    Display* probe = XOpenDisplay(NULL);
    if (!probe) { printf("test_platform: no X display, %d passed, %d failed\n", g_pass, g_fail); return g_fail ? 1 : 0; }
    XCloseDisplay(probe);
    if (!platform_init()) { printf("FAIL platform_init\n"); return 1; }
    PlatformWindow* w = platform_window_create("SegVault test", 400, 300);   // mai mostrata
    if (!w) { printf("FAIL window\n"); return 1; }
    test_input(w);
    test_scale(w);
    test_polygon(w);
    test_error_wrap(w);
    platform_window_destroy(w);
    printf("test_platform: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
