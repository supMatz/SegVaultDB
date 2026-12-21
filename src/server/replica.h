#ifndef SV_REPLICA_H
#define SV_REPLICA_H

// (PD1) replica asincrona: un filo legge il binlog di un sorgente MySQL, MariaDB o SegVault (COM_BINLOG_DUMP),
// lo applica al motore locale (src/tx/binlog_apply.c) e tiene la posizione raggiunta in <data>/replica.pos
#include "server.h"

typedef struct Replica Replica;

typedef struct {
    const char* host;
    int         port;
    const char* user;
    const char* password;
    const char* data_dir;                  // dove sta replica.pos
    const char* from_file;                 // inizio se replica.pos non c'è (NULL o "": il primo file del sorgente)
    unsigned long long from_pos;
} ReplicaConfig;

Replica* replica_start(SvServer* s, const ReplicaConfig* c, char* err, size_t errn);
void replica_stop(Replica* r);             // ferma il filo e lo aspetta (NULL: niente)

#endif
