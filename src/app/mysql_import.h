/*
SCOPO: import dei dump di MySQL / MariaDB (mysqldump, export di phpMyAdmin, script con DELIMITER come
       classicmodels, Northwind, Sakila, world): prepara lo script prima di eseguirlo.
       - DELIMITER ;; ... ;; tolti; i commenti versionati di viste, trigger, procedure e
         FOREIGN_KEY_CHECKS ("!50001 ...") diventano testo normale
       - salta SET (tranne FOREIGN_KEY_CHECKS), LOCK / UNLOCK TABLES, ALTER TABLE ... DISABLE / ENABLE KEYS
       - CREATE TABLE e il resto passano così come sono: il motore capisce il dialetto di MySQL
         (UNSIGNED, KEY, FULLTEXT, ON UPDATE, ENGINE=, CHARSET, COLLATE, SET(...), 0x.., N'..', ...)
       Nessuna dipendenza dal motore.
*/
#ifndef MYSQL_IMPORT_H
#define MYSQL_IMPORT_H

#include <stdbool.h>

typedef struct {
    int statements;     // statement nel risultato
    int skipped;        // statement saltati (SET, LOCK, ...)
    int indexes_dropped;// sempre 0: gli indici FULLTEXT / SPATIAL ora arrivano al motore
} MyImportStats;

bool  mysql_looks_like_dump(const char* sql);                 // intestazione di mysqldump / phpMyAdmin, ENGINE=, ...
char* mysql_translate(const char* sql, MyImportStats* st);    // malloc'd; NULL se manca memoria

// lettura in streaming di uno script (P4.6): i byte arrivano a pezzi, ogni statement completo esce subito con fn
// (testo senza il ';' finale; per un dump già tradotto come in mysql_translate). fn ritorna false per fermarsi.
// mysql_dump: regole dei dump (SET / LOCK saltati, START TRANSACTION -> BEGIN); DELIMITER e i commenti
// versionati valgono sempre. In memoria solo lo statement in corso e la riga incompleta
#include <stddef.h>
typedef bool (*SqlStmtFn)(void* ud, const char* stmt, size_t len);
typedef struct SqlStream SqlStream;
SqlStream* sqls_new(bool mysql_dump, SqlStmtFn fn, void* ud);
bool       sqls_feed(SqlStream* x, const char* data, size_t n);   // false = memoria esaurita
bool       sqls_finish(SqlStream* x);                             // l'ultimo statement (anche senza ';')
const MyImportStats* sqls_stats(const SqlStream* x);
long long  sqls_position(const SqlStream* x);                     // byte di testo preparato già consegnati
void       sqls_free(SqlStream* x);

#endif
