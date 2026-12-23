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

static Rect dock_area(const AppWindow* app) { return (Rect){0, TOP_H, app->win_w, app->win_h - TOP_H - app->footer_h}; }

static void compute(const AppWindow* app, const bool open[DOCK_PANELS], const int side_of[DOCK_PANELS], DockOut* out) {
    DockIn in = { .area = dock_area(app) };
    for (int s = 0; s < DOCK_SIDES; s++) {
        int tabs[DOCK_PANELS], n = dock_tabs(open, side_of, s, tabs);
        in.used[s] = n > 0; in.size[s] = g_settings.side_size[s]; in.min[s] = 120;
        for (int i = 0; i < n; i++) {
            int m = tabs[i] == DOCK_PANEL_CHAT ? 280 : SIDEBAR_MIN_W;
            if (s <= DOCK_RIGHT && m > in.min[s]) in.min[s] = m;
        }
    }
    dock_compute(&in, out);
}

void dock_layout(AppWindow* app) {
    bool open[DOCK_PANELS]; int side_of[DOCK_PANELS];
    panels(app, open, side_of);
    for (int s = 0; s < DOCK_SIDES; s++) {
        int tabs[DOCK_PANELS], n = dock_tabs(open, side_of, s, tabs);
        if (n && app->dock_active[s] != tabs[0] && (n < 2 || app->dock_active[s] != tabs[1]))
            app->dock_active[s] = tabs[0];
    }
    DockOut out;
    compute(app, open, side_of, &out);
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

static void dock_save(AppWindow* app) {
    layout_widgets(app);
    if (app->settings_path[0]) settings_save(app->settings_path);
}

void dock_reset(AppWindow* app) {
    g_settings.explorer_side = DOCK_LEFT;
    g_settings.chat_side     = DOCK_RIGHT;
    memcpy(g_settings.side_size, (int[DOCK_SIDES]){264, 400, 200, 200}, sizeof g_settings.side_size);   // come in settings.c
    dock_save(app);
}

// le quattro zone e, sotto il mouse, lo spazio che il pannello occuperà
void dock_draw_drag(AppWindow* app) {
    if (!app->dock_dragging) return;
    Rect z[DOCK_SIDES];
    dock_zone_at(dock_area(app), 0, 0, z);
    for (int s = 0; s < DOCK_SIDES; s++)
        platform_draw_rect(app->win, z[s], TH_BORDER_STRONG, 1);
    if (app->dock_drop >= 0) {
        bool open[DOCK_PANELS]; int side_of[DOCK_PANELS]; DockOut out;
        panels(app, open, side_of);
        side_of[app->dock_drag_panel] = app->dock_drop;
        compute(app, open, side_of, &out);
        platform_fill_rect(app->win, out.side[app->dock_drop], TH_ACCENT_SOFT);
        platform_draw_rect(app->win, out.side[app->dock_drop], TH_ACCENT, 2);
    }
}

static int header_at(const AppWindow* app, int x, int y) {
    Rect r;
    if (chat_header_hit(app, x, y)) return DOCK_PANEL_CHAT;
    if (dock_panel_rect(app, DOCK_PANEL_EXPLORER, &r) && rect_has((Rect){r.x, r.y, r.w, SIDEBAR_HEADER_H}, x, y) &&
        !widget_contains_point((Widget*)app->btn_refresh, x, y)) return DOCK_PANEL_EXPLORER;
    return -1;
}

static void drag_arm(AppWindow* app, int panel, int x, int y) {
    app->dock_drag_panel = panel;
    app->dock_drag_from  = (Point){x, y};
}

static void drag_end(AppWindow* app) {
    app->dock_drag_panel = app->dock_drop = -1;
    app->dock_dragging = false;
    platform_set_cursor(app->win, CURSOR_ARROW);
}

// un pannello premuto: true se l'evento appartiene al trascinamento
static bool drag_event(AppWindow* app, sEvent* evt) {
    int dx = evt->mouse_x - app->dock_drag_from.x, dy = evt->mouse_y - app->dock_drag_from.y;
    if (evt->type == EVT_MOUSE_MOVE) {
        if (dx * dx + dy * dy >= DOCK_DRAG_THRESHOLD * DOCK_DRAG_THRESHOLD) app->dock_dragging = true;
        if (!app->dock_dragging) return true;
        Rect z[DOCK_SIDES];
        app->dock_drop = dock_zone_at(dock_area(app), evt->mouse_x, evt->mouse_y, z);
        platform_set_cursor(app->win, CURSOR_HAND);
        return true;
    }
    bool dragging = app->dock_dragging;
    if (evt->type == EVT_MOUSE_UP) {
        int p = app->dock_drag_panel, s = app->dock_drop;
        drag_end(app);
        if (dragging && s >= 0) {
            if (p == DOCK_PANEL_CHAT) g_settings.chat_side = s; else g_settings.explorer_side = s;
            app->dock_active[s] = p;
            dock_save(app);
        }
    } else if (dragging && evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) drag_end(app);
    return dragging;
}

bool dock_event(AppWindow* app, sEvent* evt) {
    int mx = evt->mouse_x, my = evt->mouse_y;
    if (app->dock_drag_panel >= 0) return drag_event(app, evt);
    if (app->dock_drag >= 0) {
        int s = app->dock_drag;
        if (evt->type == EVT_MOUSE_UP) {
            app->dock_drag = -1;
            dock_save(app);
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
            if (evt->mouse_button == SV_MOUSE_LEFT) { app->dock_active[s] = tabs[i]; layout_widgets(app); drag_arm(app, tabs[i], mx, my); }
            return true;
        }
    }
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT) {
        int p = header_at(app, mx, my);
        if (p >= 0) drag_arm(app, p, mx, my);   // la pressione prosegue: resta anche un clic normale
    }
    return false;
}
