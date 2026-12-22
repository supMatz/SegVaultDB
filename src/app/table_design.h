/*
SCOPO: modello del designer di tabelle (senza GUI): la struttura di una tabella come la si
       modifica nel modulo, il caricamento dal catalogo e l'SQL che la realizza
       (CREATE TABLE per una tabella nuova, ALTER TABLE per le modifiche).
*/
#ifndef TABLE_DESIGN_H
#define TABLE_DESIGN_H

#include <stdbool.h>
#include <stddef.h>
#include "../../include/common.h"

#define DESIGN_MAX_COLS SV_MAX_COLUMNS    // tutte quelle che il motore ammette

typedef struct {
    int  orig;               // colonna originale (indice in DesignTable dell'originale), -1 = nuova
    char name[SV_MAX_NAME_LEN];
    int  type;               // indice in design_types()
    char size[16];           // VARCHAR / CHAR: lunghezza
    char def[128];           // DEFAULT come scritto ("" = nessuno, "NULL" = DEFAULT NULL)
    bool pk, notnull, unique, autoinc;
    bool index;              // CREATE INDEX sulla colonna
    char unique_name[SV_MAX_NAME_LEN];    // nome del vincolo UNIQUE esistente (per eliminarlo)
    char index_name[SV_MAX_NAME_LEN];     // nome dell'indice esistente
} DesignCol;

// ~360 KB: da allocare sullo heap o static, non sullo stack
typedef struct {
    char      name[SV_MAX_NAME_LEN];
    int       ncols;
    DesignCol cols[DESIGN_MAX_COLS];
} DesignTable;

const char* const* design_types(int* n);       // INT, BIGINT, FLOAT, DECIMAL, VARCHAR, CHAR, TEXT, BOOL, DATE, DATETIME, BLOB
bool design_type_sized(int type);              // VARCHAR / CHAR: serve la lunghezza
int  design_type_index(const char* name);      // -1 se sconosciuto

// struttura della tabella dal catalogo (orig = posizione); false se non esiste
bool design_load(DesignTable* t, const char* db, const char* table);
void design_new(DesignTable* t);                // tabella nuova con la colonna id INT PRIMARY KEY AUTO_INCREMENT
void design_add_column(DesignTable* t);

// SQL che porta da orig (NULL = tabella nuova) a cur; malloc'd, statement separati da ";\n".
// NULL + messaggio in err se la struttura non è valida.
char* design_sql(const DesignTable* orig, const DesignTable* cur, char* err, size_t errn);

// diff tra schemi (AP2): lo script che porta le tabelle di dst uguali a quelle di src (USE dst, CREATE TABLE
// per le tabelle nuove, ALTER TABLE per le colonne, DROP TABLE per quelle in più), statement chiusi da ";\n".
// malloc'd; NULL + messaggio in err se un database non esiste o non ci sono differenze.
char* design_diff_sql(const char* src, const char* dst, char* err, size_t errn);

// lo schema di db per l'assistente (AP4): SHOW CREATE TABLE di ogni tabella, fino a max byte circa.
// malloc'd ("" se non ci sono tabelle); NULL se il database non esiste.
char* design_schema_sql(const char* db, size_t max);

#endif
