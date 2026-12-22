/*
SCOPO: griglia per mostrare i risultati delle query SQL.
       Supporta: header colonne con tipo, numeri di riga, scroll verticale e
       orizzontale (rotella / Shift+rotella), hover e selezione di riga e cella,
       copia della cella (Ctrl+C), ridimensionamento delle colonne trascinando
       il bordo dell'header (doppio click = adatta), messaggi di stato
       (nessun risultato, query OK, errore).
*/

#ifndef TABLE_VIEW_H
#define TABLE_VIEW_H

#include "widget.h"
#include "../bridge/db_api.h"

#define TABLE_VIEW_ROW_H     28 // altezza righe
#define TABLE_VIEW_HEADER_H  34 // altezza header colonne
#define TABLE_VIEW_AUTOSIZE_SCAN_LIMIT 500 // righe max da scansionare per l'autosize

typedef enum {
    TABLE_MSG_NONE = 0,   // mostra la griglia (o lo stato vuoto)
    TABLE_MSG_OK,         // statement senza risultato tabellare eseguito con successo
    TABLE_MSG_ERROR,      // errore
} TableMessageKind;

typedef struct {
    Widget base;

    // dati
    QueryResult* result;
    int selected_row; // indice riga selezionata : -1 = nessuna
    int selected_col; // cella selezionata nella riga : -1 = nessuna
    int hover_row;

    // colonne
    int* col_widths;       // una per colonna del risultato (cols_cap allocate)
    bool needs_autosize;   // misura le colonne al prossimo draw (serve la finestra)
    bool* col_numeric;     // colonna con soli valori numerici (allineata a destra)
    int  cols_cap;
    int  rownum_w;         // larghezza colonna numeri di riga
    int  row_h;            // altezza delle righe (Settings: compatta / normale / ampia)
    bool show_rownum;      // colonna con i numeri di riga
    bool zebra;            // righe alterne
    const char* null_text; // come mostrare i NULL ("NULL", "(null)", ...)
    int  sort_col; // colonna di ordinamento : -1 = nessuna
    bool sort_asc; // di base impostato a true
    int* order;    // righe visualizzate (filtrate e ordinate) -> indici del risultato; NULL = tutte, in ordine
    int  view_rows; // quante righe ci sono in order (se order != NULL)

    // filtro: mostra solo le righe che contengono il testo (senza maiuscole)
    char filter[512];
    int  filter_col;    // -1 = qualsiasi colonna
    bool filter_exact;  // true = valore uguale (non "contiene")

    // ridimensionamento colonne
    int  resize_col;       // -1 = nessun resize in corso
    int  resize_start_x;
    int  resize_start_w;
    uint64_t last_header_click;

    // scroll
    int scroll_x;          // pixel
    int scroll_y;          // righe

    // messaggio al posto della griglia
    TableMessageKind msg_kind;
    char msg_title[128];
    char msg_detail[1024];
    char msg_hint[512];    // spiegazione semplice sotto il dettaglio (vuota = niente)

    // stile
    int   font_size;
    Color color_header_bg;
    Color color_header_text;
    Color color_row_even;
    Color color_row_odd;
    Color color_row_selected;
    Color color_text;
    Color color_text_null;    // colore speciale per valori NULL
    Color color_border;

    PlatformWindow* win;      // per misura testo e appunti

    // callback
    void (*on_row_select) (int row_index, void* user_data);
    void (*on_row_activate)(int row_index, void* user_data);   // doppio click o Invio su una riga
    uint64_t last_row_click;
    int      last_row_clicked;

    // modifica dei dati (window.c): riga nuova non ancora salvata e colonne modificabili
    int         draft_row;        // indice nel risultato della riga nuova (-1 = nessuna)
    const bool* draft_set;        // colonne già scritte nella riga nuova (le altre: DEFAULT)
    const bool* col_editable;     // colonne modificabili (NULL = sola lettura)
} TableView ;

TableView* table_view_create(int x, int y, int w, int h);

void table_view_apply_theme(TableView* tv); // ricarica i colori dal tema attivo

void table_view_set_result(TableView* tv, QueryResult* result); // carica un risultato di query sulla griglia

void table_view_set_hint(TableView* tv, const char* hint);
void table_view_set_message(TableView* tv, TableMessageKind kind, const char* title, const char* detail);

void table_view_clear(TableView* tv); // il risultato viene liberato in mem prima, lo fa chi chiama questa funzione

void table_view_scroll_to(TableView* tv, int row); // scroll alla riga specifica
// rettangolo della cella (riga visualizzata, colonna); false se non è visibile
bool table_view_cell_rect(TableView* tv, int view_row, int col, Rect* out);
// rifà la vista dopo una modifica delle righe del risultato (mantiene ordinamento, filtro e selezione)
void table_view_refresh(TableView* tv);
// riga visualizzata che mostra la riga del risultato src (-1 se filtrata)
int  table_view_view_row(const TableView* tv, int src);

// metriche per scrollbar
int  table_view_content_width(TableView* tv);  // pixel
int  table_view_visible_rows(TableView* tv);
int  table_view_viewport_width(TableView* tv);
void table_view_clamp_scroll(TableView* tv);

// ordina per colonna (click sull'header: crescente -> decrescente -> ordine originale)
void table_view_sort(TableView* tv, int col, bool asc);   // col < 0 = ordine originale

// filtro sulle righe: text "" = nessun filtro; col -1 = qualsiasi colonna; exact = uguaglianza
void table_view_set_filter(TableView* tv, const char* text, int col, bool exact);
bool table_view_filtered(const TableView* tv);
int  table_view_row_count(const TableView* tv);        // righe visualizzate (dopo il filtro)
int  table_view_source_row(const TableView* tv, int i); // indice nel risultato della riga visualizzata i

// esporta il risultato (nell'ordine visualizzato) come testo delimitato.
// csv = true: separatore ',' con virgolette dove serve e NULL vuoti; false: TSV con NULL letterale.
// Ritorna una stringa malloc'd (free() del chiamante) o NULL se non c'è una griglia.
char* table_view_export(TableView* tv, bool csv);

void table_view_fit_column(TableView* tv, int col);   // adatta la larghezza al contenuto
void table_view_ensure_visible(TableView* tv);        // scrolla fino alla cella selezionata

// true se (mx, my) è sul bordo ridimensionabile di una colonna (per il cursore)
bool table_view_hit_resize(TableView* tv, int mx, int my);

#endif
