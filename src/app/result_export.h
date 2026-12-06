/*
SCOPO: esportazione dei risultati della griglia in vari formati (CSV, TSV, JSON,
       Markdown, HTML, SQL INSERT). Esporta le righe visualizzate (filtro e
       ordinamento compresi); le opzioni CSV/JSON vengono da Settings.
       Funzioni pure: nessuna dipendenza dalla finestra (CR-M11), testabili da sole.
*/
#ifndef RESULT_EXPORT_H
#define RESULT_EXPORT_H

#include "../bridge/db_api.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    EXPORT_CSV, EXPORT_TSV, EXPORT_JSON, EXPORT_MARKDOWN, EXPORT_HTML, EXPORT_SQL, EXPORT_XLSX, EXPORT_PDF, EXPORT_FORMAT_COUNT
} ExportFormat;

typedef struct {
    char delimiter;      // CSV
    bool header;         // CSV / TSV
    bool null_as_text;   // CSV: NULL scritto come "NULL" (altrimenti campo vuoto)
    bool json_pretty;
    const char* table;   // SQL: tabella degli INSERT
} ExportOptions;

ExportFormat export_format_from_path(const char* path);   // dall'estensione (default CSV)
const char*  export_format_ext(ExportFormat f);           // "csv", "json", ...
const char*  export_format_name(ExportFormat f);          // "CSV", "JSON", ...

// righe di r nell'ordine order[0..nr) (NULL: 0..nr-1, l'ordine naturale): testo malloc'd (free() del chiamante) o
// NULL se r non ha colonne (o il formato è binario). La GUI passa l'ordine della griglia (filtro e ordinamento):
// vedi export_result in src/widgets/view_export.h
char* export_rows(const QueryResult* r, const int* order, int nr, ExportFormat f, const ExportOptions* opt);
bool  export_is_binary(ExportFormat f);                   // XLSX, PDF
// qualunque formato, anche binario: byte malloc'd, lunghezza in *len; title per il PDF
unsigned char* export_rows_bin(const QueryResult* r, const int* order, int nr, ExportFormat f, const ExportOptions* opt,
                               const char* title, size_t* len);

// letterale SQL di un valore: NULL, numeri così come sono, testo tra apici con '' raddoppiati
char* export_sql_literal(const Cell* c);

#endif
