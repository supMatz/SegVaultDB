/*
SCOPO: import di uno script / dump SQL da file in streaming (P4.6): letture da 1 MB, statement eseguiti man mano
       (mysql_import.c li divide e traduce i dump di MySQL), memoria costante qualunque sia il file.
       Usato da segvault-server --import e dalla GUI (Apri / esegui file). Nessuna dipendenza dalla GUI.
*/
#ifndef SV_SQL_IMPORT_H
#define SV_SQL_IMPORT_H

#include <stdbool.h>
#include <stdatomic.h>

typedef struct {
    long long bytes_total;      // dimensione del file
    long long bytes_done;       // byte letti
    long long statements;       // statement eseguiti
    long long skipped;          // statement dei dump saltati (SET, LOCK TABLES, ...)
    long long errors;           // statement falliti (con force si va avanti)
    long long rows;             // righe modificate (somma di rows_affected)
    double    seconds;
    bool      mysql_dump;       // riconosciuto come dump di MySQL / MariaDB / phpMyAdmin
    bool      cancelled;
    char      error[700];       // primo errore: "statement N (byte B): messaggio — inizio dello statement"
} SqlImportProgress;

// chiamata dopo ogni blocco letto (circa ogni MB) e alla fine
typedef void (*SqlImportProgressFn)(void* ud, const SqlImportProgress* p);

typedef struct {
    const char* database;       // USE prima di cominciare (NULL / "" = il database corrente)
    bool        force;          // continua dopo un errore (come mysql --force); altrimenti si ferma al primo
    int         batch;          // statement per transazione quando il file non gestisce le sue (0 = 1000)
    SqlImportProgressFn progress;
    void*       ud;
    atomic_int* cancel;         // != 0: ci si ferma al prossimo statement
} SqlImportOptions;

// true se tutto è andato bene (con force: anche con errori, contati in p->errors). Esegue con db_execute
// (il chiamante ha già inizializzato il motore e, se serve, è nella sua sessione)
bool sql_import_file(const char* path, const SqlImportOptions* opt, SqlImportProgress* p);

#endif
