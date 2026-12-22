// Parametri e risultati JSON condivisi da api.c (HTTP) ed embed.c (libreria in-process, EC1)
#ifndef SV_SQL_JSON_H
#define SV_SQL_JSON_H
#include "json.h"
#include "../bridge/db_api.h"

// sql con i '?' (params array) o i ':nome' (params oggetto) sostituiti da letterali SQL; NULL = errore in err
char* bind_params(const char* sql, const JsonVal* params, char* err, size_t errsz);
// una cella come valore JSON (big_str: interi oltre 2^53 come stringhe)
bool is_json_number(const char* s);
void cell_json(JsonBuf* b, const Cell* c, bool big_str);
// righe [start, end) di r; se end < num_rows e cursor_id: il resto resta nel cursore cursor_id
void result_page(JsonBuf* b, const QueryResult* r, int start, int end, bool objects, bool big_str, const char* cursor_id);
#endif
