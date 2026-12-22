/*
SCOPO: dump SQL di un database (struttura, dati, chiavi esterne, viste, trigger, routine) scritto direttamente in un
       file, a blocchi (P4.6, CR-M11): memoria costante qualunque sia il database. Usato dalla GUI (Export > Dump)
       e da segvault-server --dump. Nessuna dipendenza dalla GUI.
*/
#ifndef SV_SQL_DUMP_H
#define SV_SQL_DUMP_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int  tables;
    long long rows;
    char failed[128];   // tabella che non si è potuta leggere (niente dump a metà: il file di prima resta)
} SqlDumpStats;

// true se il file è stato scritto per intero (file temporaneo + rinomina: mai un dump troncato al posto del vecchio).
// false: err spiega (tabella illeggibile, nome non quotabile, scrittura fallita)
bool sql_dump_database(const char* db, const char* path, SqlDumpStats* st, char* err, size_t errn);
// come sopra, ma l'intestazione (CREATE DATABASE, USE) nomina "as": reimportato, il dump fa una copia di db (IM3)
bool sql_dump_database_as(const char* db, const char* as, const char* path, SqlDumpStats* st, char* err, size_t errn);

#endif
