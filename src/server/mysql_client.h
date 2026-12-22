// Client MySQL minimo (protocollo 4.1, testo, mysql_native_password e caching_sha2 via veloce): lo usano la
// migrazione da XAMPP (src/app/migrate_db.c) e la replica (replica.c). Su Windows va incluso prima di windows.h.
#ifndef SV_MYSQL_CLIENT_H
#define SV_MYSQL_CLIENT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
  #include <winsock2.h>
  typedef SOCKET msock;
  #define MC_NOSOCK INVALID_SOCKET
#else
  typedef int msock;
  #define MC_NOSOCK (-1)
#endif

typedef struct { msock fd; uint8_t seq; char version[64]; char err[300]; uint64_t affected, insert_id; } Mc;  // affected/insert_id: ultimo OK
typedef struct { uint8_t type; uint16_t charset; char name[64]; } McCol;

// una riga: v[i] NULL per NULL, l[i] la lunghezza; false ferma la lettura (con err già scritto)
typedef bool (*McRowFn)(void* ud, int nc, const McCol* c, const char* const* v, const size_t* l);

void mc_net_init(void);
// connessione a host:port (connect al più 10 s); timeout_s = attesa massima di una lettura; refused = nessuno in ascolto
bool mc_connect(Mc* m, const char* host, int port, int timeout_s, bool* refused);
void mc_close(Mc* m);
void mc_abort(Mc* m);                                   // da un altro thread: sblocca una lettura in corso
bool mc_login(Mc* m, const char* user, const char* pw);
bool mc_query(Mc* m, const char* sql, McRowFn fn, void* ud);   // query testuale; le righe vanno a fn (NULL: si scartano)
// come mc_query, e head (se c'è) riceve le colonne prima delle righe, anche quando le righe sono zero (AP1)
typedef bool (*McHeadFn)(void* ud, int nc, const McCol* c);
bool mc_query_cols(Mc* m, const char* sql, McHeadFn head, McRowFn fn, void* ud);
bool mc_rd(Mc* m, uint8_t** out, size_t* n);            // un pacchetto logico; *out da liberare
bool mc_wr(Mc* m, const uint8_t* p, size_t n);
uint64_t mc_lenenc(const uint8_t* p, size_t n, size_t* pos);
void mc_set_err(Mc* m, const uint8_t* p, size_t n);     // m->err da un pacchetto d'errore (0xff)
#endif
