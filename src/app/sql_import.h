/*
SCOPO: import di uno script / dump SQL da file in streaming (P4.6), anche compresso con gzip: letture da 1 MB,
       statement eseguiti man mano
       (mysql_import.c li divide e traduce i dump di MySQL), memoria costante qualunque sia il file.
       Usato da segvault-server --import e dalla GUI (Apri / esegui file). Nessuna dipendenza dalla GUI.
*/
#ifndef SV_SQL_IMPORT_H
#define SV_SQL_IMPORT_H

#include <stdbool.h>
#include <stdatomic.h>

typedef struct {
    long long bytes_total;      // dimensione del file
    long long bytes_done;       // byte letti (del file compresso, per un .gz: si confronta con bytes_total)
    long long text_bytes;       // byte di testo SQL (decompressi)
    long long statements;       // statement eseguiti
    long long skipped;          // statement dei dump saltati (SET, LOCK TABLES, ...)
    long long errors;           // statement falliti (con force si va avanti)
    long long rows;             // righe modificate (somma di rows_affected)
    double    seconds;
    long long resumed;          // statement saltati perché prima di start_statement
    bool      mysql_dump;       // riconosciuto come dump di MySQL / MariaDB / phpMyAdmin
    bool      gzip;             // file .gz (riconosciuto dai primi byte, non dal nome)
    bool      cancelled;
    long long failed_at;        // numero dello statement fallito per primo (0 = nessuno)
    long long resume_at;        // da dove riprendere (start_statement) dopo l'errore: failed_at, o il BEGIN
                                // della transazione del file rimasta aperta (annullata con ROLLBACK)
    char      error[700];       // primo errore: "statement N (byte B): messaggio — inizio dello statement"
} SqlImportProgress;

// chiamata dopo ogni blocco letto (circa ogni MB) e alla fine
typedef void (*SqlImportProgressFn)(void* ud, const SqlImportProgress* p);

// chiamata a ogni statement fallito: "statement N (near byte B): messaggio -- primi 80 caratteri"
typedef void (*SqlImportErrorFn)(void* ud, const char* msg);

typedef struct {
    const char* database;       // USE prima di cominciare (NULL / "" = il database corrente)
    bool        force;          // continua dopo un errore (come mysql --force); altrimenti si ferma al primo
    long long   start_statement;// > 1: riprende da questo statement (numerati come negli errori); quelli prima si
                                // saltano tranne USE e SET, che danno il contesto (database, sql_mode, ...)
    int         batch;          // statement per transazione quando il file non gestisce le sue (0 = 1000)
    SqlImportProgressFn progress;
    void*       ud;
    atomic_int* cancel;         // != 0: ci si ferma al prossimo statement
    SqlImportErrorFn on_error;  // NULL = solo il primo errore, in p->error
    void*       error_ud;
} SqlImportOptions;

// true se tutto è andato bene (con force: anche con errori, contati in p->errors). Esegue con db_execute
// (il chiamante ha già inizializzato il motore e, se serve, è nella sua sessione)
bool sql_import_file(const char* path, const SqlImportOptions* opt, SqlImportProgress* p);

#endif
