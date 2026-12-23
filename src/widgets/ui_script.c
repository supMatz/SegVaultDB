/*
SCOPO: comandi alla GUI da un file, per svilupparla e provarla senza guardare lo schermo (una persona o uno
       script): attivo solo con la variabile d'ambiente SEGVAULT_UI_SCRIPT=CARTELLA. Il file CARTELLA/cmd, quando
       compare, viene letto, cancellato ed eseguito una riga alla volta; alla fine si scrive CARTELLA/done con il
       numero del gruppo eseguito ("ok N" o l'errore). Comandi:
         shot FILE.png          la finestra com'è ora (dopo un ridisegno)
         down X Y | up X Y      (con "move" in mezzo: un trascinamento)
         move X Y | click X Y [right|ctrl] | wheel X Y DELTA
         key NOME [ctrl] [shift]  (enter escape tab backspace delete up down left right home end f1..f5 pageup
                                   pagedown, o una lettera con ctrl: key a ctrl)
         text TESTO             caratteri digitati
         mode server|editor|start
         resize W H             wait MS              quit
*/
#include "ui_script.h"
#include "window.h"
#include "../app/png_write.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char g_dir[1024];
static int  g_state = -1;            // -1 = da leggere, 0 = spento, 1 = attivo
static int  g_batch;

static bool active(void) {
    if (g_state < 0) {
        const char* d = getenv("SEGVAULT_UI_SCRIPT");
        g_state = d && d[0] ? 1 : 0;
        if (g_state) snprintf(g_dir, sizeof(g_dir), "%s", d);
    }
    return g_state == 1;
}

static void send(AppWindow* app, sEvent e) { app_window_handle_event(app, &e); }

static bool shot(AppWindow* app, PlatformWindow* win, const char* path, char* err, size_t en) {
    app_window_draw(app);
    int w = app->win_w, h = app->win_h;
    uint32_t* px = malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    if (!px) { snprintf(err, en, "out of memory"); return false; }
    bool ok = platform_read_pixels(win, (Rect){0, 0, w, h}, px) && png_write_file(path, w, h, px);
    free(px);
    if (!ok) snprintf(err, en, "cannot write %s", path);
    return ok;
}

static sKeyCode key_code(const char* n) {
    static const struct { const char* n; sKeyCode k; } K[] = {
        { "enter", KEY_ENTER }, { "escape", KEY_ESCAPE }, { "esc", KEY_ESCAPE }, { "tab", KEY_TAB },
        { "backspace", KEY_BACKSPACE }, { "delete", KEY_DELETE }, { "up", KEY_UP }, { "down", KEY_DOWN },
        { "left", KEY_LEFT }, { "right", KEY_RIGHT }, { "home", KEY_HOME }, { "end", KEY_END }, { "f1", KEY_F1 },
        { "f2", KEY_F2 }, { "f3", KEY_F3 }, { "f4", KEY_F4 }, { "f5", KEY_F5 }, { "pageup", KEY_PAGEUP },
        { "pagedown", KEY_PAGEDOWN } };
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) if (!strcasecmp(n, K[i].n)) return K[i].k;
    return KEY_NONE;
}

// una riga; false = errore in err
static bool run_line(AppWindow* app, PlatformWindow* win, char* line, bool* quit, char* err, size_t en) {
    char cmd[32] = "", a[1024] = "", b[64] = "", c[64] = "", d[64] = "";
    int n = sscanf(line, "%31s %1023s %63s %63s %63s", cmd, a, b, c, d);
    if (n < 1 || cmd[0] == '#') return true;
    sEvent e;
    memset(&e, 0, sizeof(e));
    if (!strcmp(cmd, "shot") && n >= 2) return shot(app, win, a, err, en);
    if ((!strcmp(cmd, "move") || !strcmp(cmd, "click") || !strcmp(cmd, "wheel") ||
         !strcmp(cmd, "down") || !strcmp(cmd, "up")) && n >= 3) {
        e.mouse_x = atoi(a); e.mouse_y = atoi(b);
        e.type = EVT_MOUSE_MOVE;
        send(app, e);
        if (!strcmp(cmd, "wheel")) { e.type = EVT_MOUSE_WHEEL; e.wheel_delta = n >= 4 ? atoi(c) : -1; send(app, e); }
        if (!strcmp(cmd, "click")) {
            e.mouse_button = n >= 4 && !strcmp(c, "right") ? SV_MOUSE_RIGHT : SV_MOUSE_LEFT;
            if (n >= 4 && !strcmp(c, "ctrl")) e.modifiers |= SV_MOD_CTRL;
            e.type = EVT_MOUSE_DOWN; send(app, e);
            e.type = EVT_MOUSE_UP; send(app, e);
        }
        if (!strcmp(cmd, "down") || !strcmp(cmd, "up")) {   // trascinamento: down, move…, up
            e.mouse_button = SV_MOUSE_LEFT;
            e.type = !strcmp(cmd, "down") ? EVT_MOUSE_DOWN : EVT_MOUSE_UP; send(app, e);
        }
        return true;
    }
    if (!strcmp(cmd, "key") && n >= 2) {
        e.type = EVT_KEY_DOWN;
        for (int i = 3; i <= n; i++) {
            const char* m = i == 3 ? b : i == 4 ? c : d;
            if (!strcmp(m, "ctrl")) e.modifiers |= SV_MOD_CTRL;
            if (!strcmp(m, "shift")) e.modifiers |= SV_MOD_SHIFT;
        }
        e.key = key_code(a);
        if (e.key == KEY_NONE && strlen(a) == 1) { e.key = KEY_LETTER; e.character = (unsigned char)a[0]; }
        if (e.key == KEY_NONE) { snprintf(err, en, "unknown key %.200s", a); return false; }
        send(app, e);
        e.type = EVT_KEY_UP; send(app, e);
        return true;
    }
    if (!strcmp(cmd, "text")) {
        const char* t = line + 4;
        while (*t == ' ') t++;
        for (; *t && *t != '\n'; t++) { e.type = EVT_CHAR; e.character = (unsigned char)*t; send(app, e); }
        return true;
    }
    if (!strcmp(cmd, "mode") && n >= 2) {
        app_window_set_mode(app, !strcmp(a, "server") ? APP_MODE_SERVER : !strcmp(a, "start") ? APP_MODE_START : APP_MODE_EDITOR);
        return true;
    }
    if (!strcmp(cmd, "resize") && n >= 3) { app_window_resize(app, atoi(a), atoi(b)); return true; }
    if (!strcmp(cmd, "wait") && n >= 2) {
        uint64_t until = platform_time_ms() + (uint64_t)atoi(a);
        // come il ciclo principale: il ponte del lettore di schermo risponde e i suoi eventi arrivano all'app
        while (platform_time_ms() < until && !*quit) {
            bool dirty = app_window_tick(app, platform_time_ms());
            for (sEvent ev; platform_poll_event(win, &ev); dirty = true) {
                if (ev.type == EVT_QUIT) { *quit = true; break; }
                send(app, ev);
            }
            if (dirty) app_window_draw(app);
            platform_wait_event(win, 20);
        }
        return true;
    }
    if (!strcmp(cmd, "quit")) { *quit = true; return true; }
    snprintf(err, en, "unknown command: %.60s", line);
    return false;
}

bool ui_script_poll(AppWindow* app, PlatformWindow* win, bool* quit) {
    if (!active()) return false;
    char path[1100], done[1100];
    snprintf(path, sizeof(path), "%s/cmd", g_dir);
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    char* buf = NULL;
    size_t cap = 0, len = 0;
    for (;;) {
        if (len + 4096 + 1 > cap) { cap = cap ? cap * 2 : 8192; char* nb = realloc(buf, cap); if (!nb) break; buf = nb; }
        size_t r = fread(buf + len, 1, 4096, f);
        len += r;
        if (r < 4096) break;
    }
    fclose(f);
    remove(path);
    if (!buf) return false;
    buf[len] = '\0';
    g_batch++;
    char err[300] = "";
    bool ok = true;
    for (char* l = strtok(buf, "\n"); l && ok && !*quit; l = strtok(NULL, "\n")) {
        ok = run_line(app, win, l, quit, err, sizeof(err));
        app_window_draw(app);
    }
    free(buf);
    snprintf(done, sizeof(done), "%s/done", g_dir);
    FILE* o = fopen(done, "wb");
    if (o) { fprintf(o, ok ? "ok %d\n" : "error %d: %s\n", g_batch, err); fclose(o); }
    return true;
}
