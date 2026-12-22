// IM1: la pagina Learn nella finestra. Il corso è il testo dell'editor: la pagina lo legge e ci riscrive le risposte.
#include "window_int.h"
#include "../app/i18n.h"

#include <string.h>

static Rect learn_rect(AppWindow* app) {
    return (Rect){ app->side_w + 4, TOP_H, app->win_w - app->side_w - 4, app->win_h - TOP_H - app->footer_h };
}

void learn_page_sync(AppWindow* app) {
    const char* e = textbox_get_text(app->editor);
    if (!app->job && strcmp(e ? e : "", learn_view_script(app->learn)) != 0) learn_view_load(app->learn, e ? e : "");
}

void learn_page_draw(AppWindow* app) {
    learn_page_sync(app);
    learn_view_draw(app->learn, learn_rect(app));
}

static void learn_action(AppWindow* app, LearnAction a) {
    if (a == LV_EDIT) learn_view_write_back(app->learn, app->editor);
    if (a != LV_CHECK && a != LV_EXPLAIN && a != LV_ASSIST) return;
    if (busy_guard(app)) return;   // i controlli usano il motore come Grade exercises: non durante un'altra query
    learn_view_write_back(app->learn, app->editor);
    if (a == LV_CHECK) learn_view_check(app->learn);
    else if (a == LV_EXPLAIN) learn_view_explain(app->learn);
    else {
        // shortcut: la risposta dell'assistente arriva nell'editor (pagina SQL), non accanto all'esercizio; migliorarlo in IM2 se serve
        char d[64];
        textbox_goto_offset(app->editor, (int)learn_view_answer_offset(app->learn));
        if (!design_db(app, d, sizeof(d))) return;
        snprintf(app->search_db, sizeof(app->search_db), "%s", d);
        set_page(app, PAGE_SQL);
        bar_open(app, BAR_ASSIST, false);
        line_edit_set_text(app->bar_input, tr("Explain this query step by step"));
    }
    update_session(app);
}

// come la pagina del designer: i clic nell'area e i tasti sono della pagina, tranne le scorciatoie della finestra
bool learn_page_event(AppWindow* app, sEvent* evt) {
    bool mouse = evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_WHEEL;
    if (evt->type == EVT_MOUSE_UP) { learn_action(app, learn_view_event(app->learn, evt)); return false; }
    if (mouse && !app->sidebar_drag && rect_has(learn_rect(app), evt->mouse_x, evt->mouse_y)) {
        if (evt->type == EVT_MOUSE_MOVE) { app->mouse_x = evt->mouse_x; app->mouse_y = evt->mouse_y; app->sidebar_hover = false; }
        if (evt->type == EVT_MOUSE_DOWN && app->job && evt->mouse_button != SV_MOUSE_MIDDLE) { busy_guard(app); return true; }
        learn_action(app, learn_view_event(app->learn, evt));
        return true;
    }
    if (evt->type == EVT_KEY_DOWN || evt->type == EVT_CHAR) {
        if (evt->type == EVT_KEY_DOWN) {
            bool ctrl = evt->modifiers & SV_MOD_CTRL, shift = evt->modifiers & SV_MOD_SHIFT;
            if (evt->key == KEY_F1) return false;
            if (evt->key == KEY_LETTER && ctrl && (evt->character == ',' || evt->character == 'b' || evt->character == 's' ||
                (shift && (evt->character == 't' || evt->character == 'd')) || evt->character == 'o' || evt->character == 'n')) return false;
        }
        LearnAction a = learn_view_event(app->learn, evt);
        learn_action(app, a);
        return a != LV_NONE;
    }
    return false;
}
