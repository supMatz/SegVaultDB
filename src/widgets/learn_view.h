/*
SCOPO: pagina "Learn" — gli esercizi dello script nell'editor (righe "-- @exercise <titolo>",
       vedi db_tools.h) uno alla volta: a sinistra l'elenco con l'esito, a destra la consegna,
       la casella della risposta, i pulsanti Check / Explain step by step / Ask the assistant
       e i due risultati (il tuo e quello atteso) affiancati.
       La risposta scritta qui è la stessa dello script: ogni modifica torna nell'editor
       (LV_EDIT -> learn_view_write_back) e una modifica dell'editor ricarica la pagina.
       La pagina esegue SQL solo da learn_view_check / learn_view_explain, che la finestra
       chiama quando il motore è libero (dbt_* usano l'esecutore della finestra).
*/
#ifndef LEARN_VIEW_H
#define LEARN_VIEW_H

#include "../platform/platform.h"
#include "textbox.h"

typedef enum {
    LV_NONE = 0,
    LV_REDRAW,
    LV_EDIT,      // la risposta è cambiata: learn_view_write_back sull'editor
    LV_CHECK,     // correggere l'esercizio scelto (learn_view_check)
    LV_EXPLAIN,   // piano passo per passo della risposta (learn_view_explain)
    LV_ASSIST,    // chiedere all'assistente di spiegare la risposta (learn_view_answer)
} LearnAction;

typedef struct LearnView LearnView;

LearnView*  learn_view_create(PlatformWindow* win);
void        learn_view_destroy(LearnView* v);
void        learn_view_load(LearnView* v, const char* script);   // rilegge gli esercizi (tiene quello scelto)
void        learn_view_set_data_dir(LearnView* v, const char* dir); // gli esiti si salvano in dir/learn_<corso>.txt
const char* learn_view_script(LearnView* v);                     // lo script come lo vede la pagina
const char* learn_view_answer(LearnView* v);                     // testo della casella della risposta
size_t      learn_view_answer_offset(LearnView* v);              // dove inizia la risposta nello script
TextBox*    learn_view_box(LearnView* v);                        // casella della risposta (impostazioni)
void        learn_view_apply_theme(LearnView* v);
void        learn_view_focus(LearnView* v, bool focused);

void        learn_view_draw(LearnView* v, Rect r);
LearnAction learn_view_event(LearnView* v, sEvent* evt);
bool        learn_view_tick(LearnView* v, uint64_t now_ms);

void        learn_view_check(LearnView* v);     // esegue la correzione dell'esercizio scelto
void        learn_view_explain(LearnView* v);   // piano passo per passo della risposta nella tabella di sinistra
// AS2: esercizio scelto, risposta e ultimo esito per la chat dell'assistente (mai il risultato atteso)
void        learn_view_context(LearnView* v, char* out, size_t n);
void        learn_view_write_back(LearnView* v, TextBox* editor);   // porta la risposta nell'editor (un passo annullabile)

#endif
