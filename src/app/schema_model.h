/*
SCOPO: modello del diagramma dello schema (senza GUI): tabelle con le colonne, relazioni dalle
       chiavi esterne, posizioni dei riquadri (salvate su file per database), disposizione
       automatica e l'SQL delle azioni fatte sul diagramma (relazioni, eliminazioni).
*/
#ifndef SCHEMA_MODEL_H
#define SCHEMA_MODEL_H

#include <stdbool.h>
#include "../../include/common.h"
#include <stddef.h>

typedef struct {
    char name[SV_MAX_NAME_LEN];
    char type[64];             // "INT", "VARCHAR(100)"
    bool pk, notnull, unique, autoinc;
    bool fk;                   // fa parte di una chiave esterna
} SmCol;

typedef struct {
    char  name[SV_MAX_NAME_LEN];
    int   ncols;
    SmCol* cols;               // ncols colonne (malloc'd, liberate da sm_free)
    int   x, y, w, h;          // coordinate del diagramma (w, h calcolati da chi disegna)
    bool  placed;              // posizione letta dal file o scelta dall'utente
    bool  link;                // tabella di collegamento: la chiave primaria è fatta dalle colonne di
                               // due chiavi esterne e nessuno la riferisce (in ER = relazione N:M)
    bool  pick;                // scelta col Ctrl+clic per il query builder (sm_select_sql)
} SmTable;

typedef struct {
    char name[SV_MAX_NAME_LEN];
    int  child, parent;        // indici delle tabelle (figlia = quella con la chiave esterna)
    int  ncols;
    char cols[8][SV_MAX_NAME_LEN];
    char pcols[8][SV_MAX_NAME_LEN];   // colonne riferite del genitore (la sua chiave se non indicate)
    bool optional;             // una colonna della chiave ammette NULL: (0,1) invece di (1,1)
    bool one_to_one;           // la chiave esterna è UNIQUE o è la chiave primaria della figlia
    char on_delete[16];
} SmRel;

typedef struct {
    char     db[SV_MAX_NAME_LEN];
    SmTable* t;
    int      nt;
    SmRel*   r;
    int      nr;
    char     view[128];    // riga "v ..." del file delle posizioni (stato della vista, letto da chi disegna)
} SchemaModel;

bool sm_load(SchemaModel* m, const char* db);   // dal catalogo; false se il database non esiste
void sm_free(SchemaModel* m);
int  sm_find(const SchemaModel* m, const char* table);   // -1 se non c'è
int  sm_col(const SmTable* t, const char* col);          // -1 se non c'è

// posizioni: file di testo "tabella x y" (le tabelle senza riga restano placed = false)
bool sm_load_positions(SchemaModel* m, const char* path);
bool sm_save_positions(const SchemaModel* m, const char* path);

// dispone le tabelle non ancora posizionate: genitori a sinistra, figlie a destra (w, h già noti)
void sm_auto_layout(SchemaModel* m, bool all, int gap_x, int gap_y);
// fa scendere le tabelle che si sovrappongono (a meno di gap) a una più in alto o a keep (-1: nessuna fissa);
// torna quante volte ne ha spostata una
int sm_resolve_overlaps(SchemaModel* m, int keep, int gap);

// ── SQL (malloc'd; NULL + messaggio in err se l'azione non è possibile) ──
// relazione: col = colonna della figlia ("" = crea le colonne per la chiave del genitore, anche composta)
char* sm_relation_sql(const SchemaModel* m, int child, const char* col, int parent, char* err, size_t errn);
// molti-a-molti: tabella di collegamento con le due chiavi (nome scelto in table)
char* sm_many_to_many_sql(const SchemaModel* m, int a, int b, char* table, size_t tn, char* err, size_t errn);
// elimina la chiave esterna; drop_columns: anche le sue colonne che non servono ad altro
char* sm_drop_relation_sql(const SchemaModel* m, int rel, bool drop_columns);
bool  sm_droppable_column(const SchemaModel* m, int rel, int k);
char* sm_relation_required_sql(const SchemaModel* m, int rel, bool required);   // SET / DROP NOT NULL
char* sm_drop_table_sql(const SchemaModel* m, int table);
// query builder: SELECT delle colonne di `first` e delle tabelle con pick, unite con JOIN sulle chiavi
// esterne (passando per una tabella di collegamento se serve); errore se una tabella non è collegata
char* sm_select_sql(const SchemaModel* m, int first, char* err, size_t errn);

#endif
