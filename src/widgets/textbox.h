/*
SCOPO: Widget di input testo multilinea per l'editor SQL.
       Supporta: cursore UTF-8, selezione (mouse e tastiera), copia/taglia/incolla,
       annulla/ripeti, syntax highlighting SQL, numeri di riga, evidenziazione
       della riga corrente, dello statement corrente e delle parentesi,
       auto-indentazione, auto-chiusura di parentesi e apici, commento di righe,
       zoom del font, scroll con rotella e marcatore della riga di errore.

       Scorciatoie principali:
         Ctrl+Enter        esegue la selezione o lo statement sotto il cursore
         Ctrl+A/C/X/V      seleziona tutto / copia / taglia / incolla
         Ctrl+Z, Ctrl+Y    annulla / ripeti (anche Ctrl+Shift+Z)
         Ctrl+D            duplica riga
         Ctrl+/            commenta / decommenta le righe selezionate
         Tab / Shift+Tab   indenta / de-indenta
         Ctrl + rotella    zoom (anche Ctrl + '+' / '-' / '0')
*/

#ifndef TEXTBOX_H
#define TEXTBOX_H

#include "widget.h"
#include "platform_compat.h"

// lunghezza massima del testo: 16 MB, come la soglia oltre cui la GUI importa i file SQL in streaming. Prima 64 KB:
// un dump di 15 000 righe si apriva troncato (e salvarlo troncava il file) e oltre il limite Invio non scriveva niente
#define TEXTBOX_MAX_LEN   (16 * 1024 * 1024)
#define TEXTBOX_UNDO_CAP  256             // passi di annulla memorizzati
#define TEXTBOX_UNDO_BYTES (64LL << 20)   // e memoria delle loro copie del testo: oltre, si scartano i più vecchi

typedef struct {
    char* text;
    int   len;
    int   cursor;
    int   anchor;
} TextSnapshot;

// ── autocompletamento ──
#define TEXTBOX_POPUP_MAX   200   // risultati massimi nel popup
#define TEXTBOX_POPUP_ROWS    9   // righe visibili

typedef enum {
    COMP_KEYWORD, COMP_TYPE, COMP_FUNC, COMP_DATABASE, COMP_TABLE, COMP_VIEW, COMP_COLUMN
} CompletionKind;

typedef struct {
    char name[SV_MAX_NAME_LEN];
    char detail[64];   // es. tipo della colonna
    char parent[SV_MAX_NAME_LEN];   // tabella di appartenenza (colonne)
    CompletionKind kind;
} CompletionItem;

typedef struct {
    Widget base;

    // contenuto (UTF-8)
    char* text;
    int   text_len;
    int   text_cap;        // capacità allocata nel buffer

    // indice di inizio di ogni riga (ricostruito ad ogni modifica)
    int*  line_starts;
    int   num_lines;
    int   lines_cap;

    // cursore e selezione (offset in byte)
    int   cursor_pos;      // posizione cursore nel testo
    int   cursor_line;     // riga del cursore (0-based)
    int   cursor_col;      // colonna del cursore in caratteri (0-based)
    int   sel_anchor;      // altro estremo della selezione (-1 = nessuna selezione)
    int   pref_col;        // colonna "desiderata" per i movimenti su/giù
    uint64_t cursor_blink; // timestamp dell'ultimo blink del cursore
    bool  cursor_visible;

    // mouse
    bool     dragging;
    int      drag_unit;    // 1 caratteri, 2 parole intere, 3 righe intere
    int      drag_a, drag_b; // parola o riga del doppio/triplo clic: resta sempre selezionata
    uint64_t last_click_ms;
    int      click_count;
    int      last_click_x, last_click_y;

    // scroll
    int scroll_x;          // pixel scrollati orizzontalmente
    int scroll_y;          // prima riga visibile

    // annulla / ripeti
    TextSnapshot undo[TEXTBOX_UNDO_CAP];
    int          undo_count;
    TextSnapshot redo[TEXTBOX_UNDO_CAP];
    int          redo_count;
    int          last_edit_kind;
    uint64_t     last_edit_ms;

    // metriche (aggiornate in draw)
    int font_size;
    int line_height;       // altezza riga in pixel
    int char_w;            // larghezza di un carattere monospace
    int gutter_w;          // larghezza colonna numeri di riga
    int pad_top;

    // stile e opzioni (Settings)
    bool show_line_nums;
    bool opt_highlight_line;   // sfondo sulla riga del cursore
    bool opt_auto_close;       // ( ' " ` inseriscono anche la chiusura
    bool opt_auto_popup;       // suggerimenti mentre si scrive (false = solo Ctrl+Space)
    bool opt_blink;            // cursore lampeggiante
    bool opt_kw_lower;         // parole chiave suggerite in minuscolo
    const char* placeholder;

    // riga da evidenziare come errore (-1 = nessuna)
    int error_line;

    // autocompletamento: oggetti dello schema forniti dalla finestra + parole SQL
    CompletionItem* comp_items;
    int   comp_count;
    CompletionItem* popup_items;   // risultati filtrati (copie)
    int   popup_n;
    bool  popup_open;
    int   popup_start;     // offset di inizio della parola da completare
    int   popup_sel;
    int   popup_scroll;
    Rect  popup_rect;      // area del popup (calcolata nel disegno)

    // ricerca (evidenziata nel testo quando search[0] != 0)
    char  search[256];
    bool  search_case;     // distingue maiuscole/minuscole
    bool  search_word;     // solo parole intere

    PlatformWindow* win;   // per appunti e misura del testo

    // cache del disegno (un testo di molti MB non si rianalizza a ogni frame): valide finché edit_seq non cambia
    unsigned edit_seq;      // cresce a ogni modifica del testo
    int* lex_ck; int lex_ck_n, lex_ck_cap;            // punti di ripresa del lessico: coppie (inizio riga, stato), crescenti
    unsigned st_seq;   int st_cursor; int st_l0, st_l1;  // righe dello statement corrente per st_cursor
    int cw_cache; unsigned cw_seq; bool cw_valid;  // colonne della riga più lunga + 4, valide finché edit_seq non cambia
    int reserve_r, reserve_b;  // px tenuti per le barre di scorrimento (destra, sotto)
    int minimap; bool minimap_drag;  // minimappa a destra del testo (MINIMAP_W px), trascinamento in corso


    // -- callback --
    void (*on_change)(const char* text, void* user_data);
    void (*on_execute)(const char* text, void* user_data); // Ctrl+Enter: testo da eseguire
    void (*on_limit)(void* user_data);   // una modifica rifiutata perché il testo supererebbe TEXTBOX_MAX_LEN
} TextBox;

TextBox* textbox_create(int x, int y, int w, int h); // editor SQL

void textbox_set_text(TextBox* tb, const char* text); // imposta il testo (annullabile)

const char* textbox_get_text(TextBox* tb); // ritorna il testo corrente della tb
void textbox_clear_history(TextBox* tb);    // dimentica annulla/ripeti (testo caricato da un'altra fonte)

void textbox_clear(TextBox* tb); // pulizia contenuto tb

void textbox_insert(TextBox* tb, const char* text); // inserisce testo al cursore (sostituisce la selezione)

// sostituisce [start, end) con text in un unico passo annullabile; select = seleziona il testo inserito
void textbox_replace_text(TextBox* tb, int start, int end, const char* text, bool select);
// rende il testo uguale a text riscrivendo solo la parte che cambia; le scritture entro 1,5 s l'una dall'altra fanno
// un solo passo da annullare (come la digitazione): la pagina Learn riscrive la risposta nell'editor a ogni tasto
void textbox_sync_typed(TextBox* tb, const char* text);

bool textbox_tick(TextBox* tb, uint64_t now_ms); // blink del cursore; true se serve ridisegnare

void textbox_focus(TextBox* tb, bool focused);

void textbox_set_indent(int spaces);   // spazi per livello di indentazione (2, 4, 8)
int  textbox_indent(void);

bool  textbox_has_selection(TextBox* tb);
char* textbox_get_selection(TextBox* tb);      // malloc'd, free() del chiamante; NULL se vuota
void  textbox_get_selection_range(TextBox* tb, int* start, int* end);

// testo da eseguire con Ctrl+Enter: la selezione o lo statement sotto il cursore.
// ritorna l'offset di inizio nel testo (per mappare gli errori sulle righe), -1 se vuoto
int   textbox_get_run_text(TextBox* tb, char** out);

int   textbox_line_of_offset(TextBox* tb, int offset);
int   textbox_visible_lines(TextBox* tb);
#define MINIMAP_W 90
int   textbox_minimap_first(TextBox* tb, int map_h);        // prima riga disegnata nella minimappa alta map_h px
int   textbox_minimap_line_at(TextBox* tb, int map_h, int y); // riga sotto y (px dalla cima della minimappa)
int   textbox_content_width(TextBox* tb);  // larghezza del testo più lungo + margine, in px
int   textbox_text_width(TextBox* tb);     // larghezza visibile dell'area del testo, in px
void  textbox_set_error_line(TextBox* tb, int line);   // -1 per rimuovere
void  textbox_scroll_to_line(TextBox* tb, int line);

// ── autocompletamento ──
void  textbox_set_completions(TextBox* tb, const CompletionItem* items, int count); // copia l'elenco
void  textbox_draw_overlay(TextBox* tb, PlatformWindow* win, Rect area);  // popup sopra a tutto (area = finestra)
bool  textbox_popup_contains(TextBox* tb, int x, int y);

// ── ricerca e sostituzione ──
void  textbox_set_search(TextBox* tb, const char* query, bool match_case, bool whole_word); // NULL o "" = nessuna
bool  textbox_find_next(TextBox* tb, bool backwards, bool from_selection_start); // seleziona il risultato; false se nessuno
int   textbox_search_count(TextBox* tb, int* current);  // totale risultati; current = indice 1-based di quello selezionato (0 = nessuno)
bool  textbox_replace_current(TextBox* tb, const char* repl); // sostituisce il risultato selezionato e passa al successivo
int   textbox_replace_all(TextBox* tb, const char* repl);     // ritorna quante sostituzioni
char* textbox_word_or_selection(TextBox* tb);                 // malloc'd: selezione su una riga o parola sotto il cursore

void  textbox_goto_line(TextBox* tb, int line);               // 0-based, porta il cursore all'inizio della riga
int   textbox_goto_offset(TextBox* tb, int off);              // cursore sul byte off; ritorna la colonna (1-based)

#endif
