#ifndef SV_BINLOG_H
#define SV_BINLOG_H

// ─────────────────────────────────────────────────────────────────
// FILE: src/tx/binlog.h
// SCOPO: (P4.4 fase 3) log binario nel formato di MySQL (v4, eventi a righe, CRC32), per le repliche
//        MySQL/MariaDB (COM_BINLOG_DUMP) e per SHOW BINARY LOGS / MASTER STATUS / BINLOG EVENTS.
//        File: <data>/binlog/binlog.000001 … + binlog.index. Acceso con SET GLOBAL log_bin = ON
//        (marcatore <data>/binlog/ON, sopravvive al riavvio).
//        Le righe di una transazione si accumulano in un BlTx (per sessione) e finiscono nel file
//        solo al COMMIT: BEGIN, TABLE_MAP + WRITE/UPDATE/DELETE_ROWS_v2, XID. ROLLBACK le scarta,
//        ROLLBACK TO SAVEPOINT le tronca al segno del savepoint.
//        Limite: niente commit a due fasi col WAL. Una caduta fra il COMMIT nel WAL e la scrittura
//        nel binlog perde quella transazione dal binlog (non dal database).
// ─────────────────────────────────────────────────────────────────

#include "../table/tuple.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct BlTx BlTx;

bool bl_open(const char* data_dir);     // all'avvio del motore: riprende se il marcatore c'è
void bl_close(void);
bool bl_enabled(void);
bool bl_set_enabled(bool on, char* err, size_t errn);

// una riga cambiata. logtype: LOG_INSERT / LOG_DELETE / LOG_UPDATE / LOG_UPDATE_MOVE (wal.h)
void bl_row(BlTx** tx, const char* db, const TableSchema* ts, uint8_t logtype, const Tuple* newt, const Tuple* oldt);
size_t bl_tx_mark(BlTx* tx);                  // chiude il ROWS aperto: il segno cade su un confine
void bl_tx_truncate(BlTx* tx, size_t mark);
bool bl_tx_commit(BlTx* tx, uint64_t xid);   // scrive e svuota (NULL o vuota: niente)
void bl_tx_free(BlTx* tx);
bool bl_query(const char* db, const char* sql, size_t len);   // DDL: un QUERY a sé

// ── N1: eventi per riga ai siti iscritti (GET /api/v1/live) ──
// Con almeno un iscritto le righe si raccolgono anche a binlog spento; al COMMIT vanno in un anello in memoria.
// op: 'I' / 'U' / 'D', 'T' = tabella cambiata senza chiave (niente chiave primaria o UNIQUE su colonne NOT NULL).
// key: i valori della chiave separati da "," (chiave composta "5,2")
typedef struct { uint64_t seq; char op; char db[SV_MAX_NAME_LEN]; char table[SV_MAX_NAME_LEN]; char key[128]; } BlLive;
bool bl_collecting(void);                    // binlog acceso o qualcuno in ascolto: le righe vanno raccolte
void bl_live_listen(int delta);              // +1 all'iscrizione, -1 all'uscita
uint64_t bl_live_seq(void);                  // ultimo evento pubblicato
// eventi con seq > *from (al più max); ritorna quanti, -1 se *from è uscito dall'anello (eventi persi: *from = l'ultimo)
int bl_live_read(uint64_t* from, BlLive* out, int max);

// ── lettura ──
typedef struct { char name[32]; int64_t size; } BlFile;
int  bl_list(BlFile* out, int max);                  // file in ordine; ritorna quanti
bool bl_status(char* file, size_t fn, int64_t* pos); // file corrente e fine
bool bl_purge(const char* to, int64_t before_us, char* err, size_t errn);   // to NULL: per data (us)
bool bl_reset(char* err, size_t errn);               // RESET MASTER
// lettore di eventi da file:pos (pos < 4: dal primo evento). follow: segue i ROTATE e attende i nuovi
// eventi (COM_BINLOG_DUMP). next: 1 = evento in *ev (header + corpo + CRC, valido fino alla chiamata
// successiva), 0 = niente (fine se !follow, o attesa di wait_ms scaduta), -1 = errore.
typedef struct BlReader BlReader;
BlReader* bl_reader_open(const char* file, int64_t pos, bool follow);
int  bl_reader_next(BlReader* r, const uint8_t** ev, uint32_t* len, int wait_ms);
const char* bl_reader_file(const BlReader* r);       // file del prossimo evento
int64_t bl_reader_pos(const BlReader* r);
void bl_reader_close(BlReader* r);
void bl_set_max_size(int64_t n);                     // soglia di rotazione (test)
uint32_t bl_server_id(void);
const char* bl_server_uuid(void);                    // @@server_uuid, tenuto in <data>/auto.cnf

// COM_BINLOG_DUMP: eventi costruiti al volo (header + corpo + CRC in out; ritorna la lunghezza, 0 se cap non basta)
uint32_t bl_make_rotate(const char* file, int64_t pos, uint8_t* out, size_t cap);     // ROTATE artificiale
uint32_t bl_make_heartbeat(const char* file, int64_t pos, uint8_t* out, size_t cap);
void bl_event_zero_logpos(uint8_t* ev, uint32_t len);  // FDE oltre la posizione 4: log_pos 0, CRC rifatto
void bl_event_recrc(uint8_t* ev, uint32_t len);
bool bl_event_crc_ok(const uint8_t* ev, uint32_t len);   // gli ultimi 4 byte sono il CRC32 del resto

// decodifica minima per SHOW BINLOG EVENTS: nome del tipo e info leggibile
const char* bl_event_name(uint8_t type);
void bl_event_info(const uint8_t* ev, uint32_t len, char* out, size_t on);

#endif
