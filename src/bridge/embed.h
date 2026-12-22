/*
SCOPO: API C minima di libsegvault.so (EC1), per i binding in-process (Python, Node, .NET) al posto di SQLite.
       Il motore gira nel processo che carica la libreria: niente server, niente rete.
USO:   svdb_open(dir) una volta; svdb_query(sql, params_json) restituisce il JSON della /query HTTP
       ({"ok":..,"results":[..],"error":{..}}), da liberare con svdb_free; svdb_close alla fine.
       Database corrente e transazione restano tra una chiamata e l'altra, come in una connessione SQLite.
*/
#ifndef SV_EMBED_H
#define SV_EMBED_H

#define SVDB_API __attribute__((visibility("default")))

SVDB_API int         svdb_open(const char* dir);     // 0 = aperto; altrimenti svdb_errmsg() dice perché
SVDB_API const char* svdb_errmsg(void);
SVDB_API char*       svdb_query(const char* sql, const char* params_json);   // params_json: NULL, "[..]" o "{..}"
SVDB_API void        svdb_free(char* p);
SVDB_API void        svdb_close(void);
SVDB_API const char* svdb_version(void);

#endif
