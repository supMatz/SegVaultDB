/*
SCOPO: utilità testuali SQL lato GUI (nessuna dipendenza dal motore DB).
       - divisione di uno script in statement separati da ';'
         ignorando i ';' dentro stringhe e commenti
       - individuazione dello statement sotto il cursore
       - riconoscimento keyword/tipi/funzioni per il syntax highlighting
*/

#ifndef SQL_TEXT_H
#define SQL_TEXT_H

#include <stdbool.h>

typedef struct {
    int start;       // primo byte dello statement (subito dopo il ';' precedente)
    int code_start;  // primo byte che non è spazio o commento
    int end;         // byte del ';' finale (o fine testo) — escluso
    int end_semi;    // byte dopo il ';' (== end se manca il ';')
    bool has_code;   // false se contiene solo spazi/commenti
} SqlRange;

// divide il testo in statement; ritorna quanti ne ha scritti in out (max max_out)
int  sql_split(const char* s, int len, SqlRange* out, int max_out);

// statement che contiene la posizione pos; false se non c'è codice
bool sql_statement_at(const char* s, int len, int pos, SqlRange* out);
// lo stesso dividendo da from (un punto fuori da stringhe e commenti) a poco dopo pos: 1 trovato, 0 niente codice,
// -1 la finestra non basta (niente trovato, o lo statement parte da from): riprovare da più indietro
int  sql_statement_from(const char* s, int len, int from, int pos, SqlRange* out);

// classificazione parole per l'highlighting
typedef enum { SQL_WORD_IDENT, SQL_WORD_KEYWORD, SQL_WORD_TYPE, SQL_WORD_FUNC, SQL_WORD_LITERAL } SqlWordKind;
SqlWordKind sql_classify_word(const char* w, int len);

// formatta uno script SQL: keyword maiuscole, una clausola per riga, AND/OR indentati,
// colonne di CREATE TABLE una per riga, spaziatura normalizzata. Stringhe e commenti
// restano invariati. Ritorna una stringa malloc'd (free() del chiamante) o NULL.
char* sql_format(const char* s, int len);
extern int  g_sql_format_indent;   // spazi per livello (Settings)
extern bool g_sql_format_lower;    // parole chiave in minuscolo (Settings)

// elenco statico delle parole note di un tipo (per l'autocompletamento); ritorna quante sono
int sql_word_list(SqlWordKind kind, const char* const** out);

#endif
