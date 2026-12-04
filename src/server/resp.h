/*
SCOPO: un Redis compatibile dentro SegVault (P4.11): protocollo RESP2 su 127.0.0.1:6379, dati in memoria. Basta per
       la cache e le sessioni di Laravel e Symfony, gli object cache di WordPress (Predis, phpredis) e i test: stringhe
       con scadenza, hash, liste (anche BLPOP / BRPOP), insiemi, insiemi ordinati di base, SELECT (16 database),
       MULTI / EXEC / WATCH, SCAN / KEYS, pub/sub, INFO. Un solo lock per tutti i dati (le operazioni sono atomiche
       come in Redis). Niente Lua (EVAL risponde con un errore chiaro: le code di Laravel vanno col driver database),
       niente salvataggio su disco (i dati si perdono alla chiusura, come una cache). Un tetto di memoria: oltre, le
       scritture sono rifiutate con OOM, come Redis con maxmemory e noeviction.
*/
#ifndef SV_RESP_H
#define SV_RESP_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef _WIN32
  #include <winsock2.h>
  typedef SOCKET resp_sock;
#else
  typedef int resp_sock;
#endif

typedef struct RespStore RespStore;

RespStore* resp_store_new(long long max_bytes);   // 0 = 256 MB
void       resp_store_free(RespStore* r);
long long  resp_keys(RespStore* r);               // chiavi in tutti i database (cruscotto, test)
long long  resp_bytes(RespStore* r);              // memoria stimata dei dati
// una connessione (dal suo thread): risponde ai comandi finché il client non chiude, QUIT o stop
void       resp_serve(RespStore* r, resp_sock fd, atomic_int* stop);

#endif
