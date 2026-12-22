// AP1: l'editor SQL collegato a un altro server MySQL/MariaDB (alla HeidiSQL) con il client di src/server/mysql_client.c.
// Le istruzioni vanno al server remoto e tornano come QueryResult, così la griglia le mostra come quelle locali.
#ifndef SV_REMOTE_DB_H
#define SV_REMOTE_DB_H
#include <stdbool.h>
#include <stddef.h>
#include "../bridge/db_api.h"

typedef struct RemoteDb RemoteDb;

// "utente:password@host:porta/database" (password, porta e database facoltativi; porta 3306)
bool remote_parse_url(const char* url, char* user, size_t un, char* pw, size_t pn, char* host, size_t hn, int* port,
                      char* db, size_t dn);
RemoteDb* remote_open(const char* host, int port, const char* user, const char* pw, const char* db, char* err, size_t errn);
// sempre un risultato (success false con error in caso di errore); si riconnette se la connessione è caduta
QueryResult* remote_execute(RemoteDb* r, const char* sql);
void remote_cancel(RemoteDb* r);                        // da un altro thread: interrompe l'istruzione in corso
void remote_close(RemoteDb* r);
const char* remote_label(const RemoteDb* r);            // "utente@host:porta" e la versione del server
#endif
