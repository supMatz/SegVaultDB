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

// striscia delle linguette (vuota se sul lato c'è un solo pannello) e rettangolo di ogni linguetta
static int tab_rects(const AppWindow* app, int s, int tabs[DOCK_PANELS], Rect out[DOCK_PANELS]) {
    bool open[DOCK_PANELS]; int side_of[DOCK_PANELS];
    panels(app, open, side_of);
    int n = dock_tabs(open, side_of, s, tabs);
    if (n < 2) return 0;
    Rect r = app->dock_rect[s];
    int w = SV_MIN(r.w / n, 160);
    for (int i = 0; i < n; i++) out[i] = (Rect){r.x + i * w, r.y, w, DOCK_TAB_H};
    return n;
}

// i DOCK_HANDLE pixel fra il lato e l'area centrale
static bool handle_rect(const AppWindow* app, int s, Rect* h) {
    bool open[DOCK_PANELS]; int side_of[DOCK_PANELS], tabs[DOCK_PANELS];
    panels(app, open, side_of);
    if (!dock_tabs(open, side_of, s, tabs)) return false;
    Rect r = app->dock_rect[s];
    if (s == DOCK_LEFT)       *h = (Rect){r.x + r.w, r.y, DOCK_HANDLE, r.h};
    else if (s == DOCK_RIGHT) *h = (Rect){r.x - DOCK_HANDLE, r.y, DOCK_HANDLE, r.h};
    else if (s == DOCK_TOP)   *h = (Rect){r.x, r.y + r.h, r.w, DOCK_HANDLE};
    else                      *h = (Rect){r.x, r.y - DOCK_HANDLE, r.w, DOCK_HANDLE};
    return true;
}

void dock_draw_tabs(AppWindow* app) {
    PlatformWindow* win = app->win;
    for (int s = 0; s < DOCK_SIDES; s++) {
        Rect h, tr_[DOCK_PANELS]; int tabs[DOCK_PANELS];
        if (!handle_rect(app, s, &h)) continue;
        platform_fill_rect(win, h, app->dock_drag == s || app->dock_hover == s ? TH_ACCENT : TH_BORDER);
        int n = tab_rects(app, s, tabs, tr_);
        if (n) platform_fill_rect(win, (Rect){app->dock_rect[s].x, app->dock_rect[s].y, app->dock_rect[s].w, DOCK_TAB_H}, TH_BG);
        for (int i = 0; i < n; i++) {
            Rect t = tr_[i];
            bool on = app->dock_active[s] == tabs[i];
            const char* name = tabs[i] == DOCK_PANEL_CHAT ? tr("Assistant") : tr("Explorer");
            if (on) {
                platform_fill_rect(win, t, TH_SURFACE);
                platform_fill_rect(win, (Rect){t.x, t.y + t.h - 2, t.w, 2}, TH_ACCENT);
            }
            platform_draw_text_ex(win, name, -1, (Point){t.x + 12, ui_text_y(win, t, TH_FONT_SMALL, FONT_UI)},
                                  on ? TH_TEXT : TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
        }
    }
}

static void dock_resize(AppWindow* app, int s, int mx, int my) {
    Rect r = app->dock_rect[s];
    int v = s == DOCK_LEFT ? mx - r.x : s == DOCK_RIGHT ? r.x + r.w - mx
          : s == DOCK_TOP ? my - r.y : r.y + r.h - my;
    g_settings.side_size[s] = SV_CLAMP(v, 120, 4000);
    layout_widgets(app);
    g_settings.side_size[s] = s <= DOCK_RIGHT ? app->dock_rect[s].w : app->dock_rect[s].h;   // si salva la misura che si vede
}

bool dock_event(AppWindow* app, sEvent* evt) {
    int mx = evt->mouse_x, my = evt->mouse_y;
    if (app->dock_drag >= 0) {
        int s = app->dock_drag;
        if (evt->type == EVT_MOUSE_UP) {
            app->dock_drag = -1;
            if (app->settings_path[0]) settings_save(app->settings_path);
            return true;
        }
        if (evt->type != EVT_MOUSE_MOVE) return false;
        dock_resize(app, s, mx, my);
        platform_set_cursor(app->win, s <= DOCK_RIGHT ? CURSOR_RESIZE_H : CURSOR_RESIZE_V);
        return true;
    }
    if (evt->type != EVT_MOUSE_MOVE && evt->type != EVT_MOUSE_DOWN) return false;
    if (evt->type == EVT_MOUSE_MOVE) app->dock_hover = -1;
    if (app->splitter_drag) return false;
    for (int s = 0; s < DOCK_SIDES; s++) {
        Rect h, t[DOCK_PANELS]; int tabs[DOCK_PANELS];
        if (handle_rect(app, s, &h) && rect_has(h, mx, my)) {
            if (evt->type == EVT_MOUSE_DOWN) { if (evt->mouse_button == SV_MOUSE_LEFT) app->dock_drag = s; return true; }
            app->dock_hover = s;
            platform_set_cursor(app->win, s <= DOCK_RIGHT ? CURSOR_RESIZE_H : CURSOR_RESIZE_V);
            return true;
        }
        int n = tab_rects(app, s, tabs, t);
        for (int i = 0; i < n; i++) {
            if (!rect_has(t[i], mx, my)) continue;
            if (evt->type == EVT_MOUSE_MOVE) { platform_set_cursor(app->win, CURSOR_HAND); return true; }
            if (evt->mouse_button == SV_MOUSE_LEFT) { app->dock_active[s] = tabs[i]; layout_widgets(app); }
            return true;
        }
    }
    return false;
}
