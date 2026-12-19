#include "folder_pick.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

// stato globale e non nel pannello: il thread può sopravvivere al campo (si confronta solo il puntatore)
static struct {
    bool            active;
    atomic_int      done;
    int             result;
    LineEdit*       le;
    PlatformThread* th;
    char            title[96], initial[1100], out[1100];
} g_fp;

#ifndef _WIN32                                        // Windows: modale, nessun thread
static void worker(void* arg) {
    (void)arg;
    g_fp.result = platform_file_dialog(NULL, FILE_DIALOG_FOLDER, g_fp.title, NULL, g_fp.initial, g_fp.out, sizeof(g_fp.out));
    atomic_store(&g_fp.done, 1);
}
#endif

bool folder_pick_start(PlatformWindow* win, LineEdit* le, const char* title) {
    if (!le) return false;
    if (g_fp.active && atomic_load(&g_fp.done)) {            // finita ma mai letta (il campo è sparito): si libera
        if (g_fp.th) { platform_thread_join(g_fp.th); g_fp.th = NULL; }
        g_fp.active = false;
    }
    if (g_fp.active) return false;
    const char* t = le->text, *home = getenv("HOME");
    if (!home) home = getenv("USERPROFILE");
    if (t[0] == '~' && home) snprintf(g_fp.initial, sizeof(g_fp.initial), "%s%s", home, t + 1);
    else snprintf(g_fp.initial, sizeof(g_fp.initial), "%s", t);
    snprintf(g_fp.title, sizeof(g_fp.title), "%s", title ? title : "");
    g_fp.le = le;
    g_fp.out[0] = '\0';
    g_fp.result = -1;
    atomic_store(&g_fp.done, 0);
    g_fp.active = true;
#ifdef _WIN32
    g_fp.result = platform_file_dialog(win, FILE_DIALOG_FOLDER, g_fp.title, NULL, g_fp.initial, g_fp.out, sizeof(g_fp.out));
    atomic_store(&g_fp.done, 1);
#else
    (void)win;
    g_fp.th = platform_thread_start(worker, NULL);
    if (!g_fp.th) worker(NULL);
#endif
    return true;
}

int folder_pick_poll(LineEdit* le) {
    if (!g_fp.active || g_fp.le != le || !atomic_load(&g_fp.done)) return 0;
    if (g_fp.th) { platform_thread_join(g_fp.th); g_fp.th = NULL; }
    g_fp.active = false;
    if (g_fp.result == 1) line_edit_set_text(le, g_fp.out);
    return g_fp.result == 1 ? 1 : g_fp.result < 0 ? -1 : 0;
}
