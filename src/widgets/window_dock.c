// window_dock.c: pannelli agganciati ai lati (Explorer, assistente), linguette e bordi trascinabili
#include "../app/i18n.h"
#include "window_int.h"
#include <string.h>

static void panels(const AppWindow* app, bool open[DOCK_PANELS], int side_of[DOCK_PANELS]) {
    open[DOCK_PANEL_EXPLORER]    = g_settings.show_sidebar;
    open[DOCK_PANEL_CHAT]        = chat_visible(app);
    side_of[DOCK_PANEL_EXPLORER] = g_settings.explorer_side;
    side_of[DOCK_PANEL_CHAT]     = g_settings.chat_side;
}

void dock_layout(AppWindow* app) {
    bool open[DOCK_PANELS]; int side_of[DOCK_PANELS];
    panels(app, open, side_of);
    DockIn in = { .area = {0, TOP_H, app->win_w, app->win_h - TOP_H - app->footer_h} };
    for (int s = 0; s < DOCK_SIDES; s++) {
        int tabs[DOCK_PANELS], n = dock_tabs(open, side_of, s, tabs);
        in.used[s] = n > 0; in.size[s] = g_settings.side_size[s]; in.min[s] = 120;
        for (int i = 0; i < n; i++) {
            int m = tabs[i] == DOCK_PANEL_CHAT ? 280 : SIDEBAR_MIN_W;
            if (s <= DOCK_RIGHT && m > in.min[s]) in.min[s] = m;
        }
        if (n && app->dock_active[s] != tabs[0] && (n < 2 || app->dock_active[s] != tabs[1]))
            app->dock_active[s] = tabs[0];
    }
    DockOut out;
    dock_compute(&in, &out);
    memcpy(app->dock_rect, out.side, sizeof out.side);
    app->center = out.center;
}

bool dock_panel_rect(const AppWindow* app, int panel, Rect* r) {
    bool open[DOCK_PANELS]; int side_of[DOCK_PANELS];
    panels(app, open, side_of);
    if (!open[panel]) return false;
    int s = side_of[panel], tabs[DOCK_PANELS], n = dock_tabs(open, side_of, s, tabs);
    if (n > 1 && app->dock_active[s] != panel) return false;
    *r = app->dock_rect[s];
    if (n > 1) { r->y += DOCK_TAB_H; r->h -= DOCK_TAB_H; }
    return r->w > 0 && r->h > 0;
}

bool dock_panel_shown(const AppWindow* app, int panel) { Rect r; return dock_panel_rect(app, panel, &r); }
