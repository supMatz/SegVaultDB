#ifndef SV_BINLOG_APPLY_H
#define SV_BINLOG_APPLY_H

// ─────────────────────────────────────────────────────────────────
// FILE: src/tx/binlog_apply.h
// SCOPO: (PD1) il lato replica del binlog: legge gli eventi di un sorgente MySQL, MariaDB o SegVault
//        (formato v4, binlog_format=ROW) e li trasforma in SQL da eseguire sul database locale.
//        Decodifica pura: l'SQL esce da una callback e le colonne locali arrivano da un'altra, così il
//        codice si prova (e si fuzza) senza il motore. Il filo che parla col sorgente è in server/replica.c.
//        ROWS → REPLACE INTO / UPDATE … WHERE chiave / DELETE … WHERE chiave; QUERY → BEGIN, COMMIT o DDL;
//        XID → COMMIT. La posizione (file, offset) avanza a ogni evento; va salvata ai confini (ba_event = 1).
// ─────────────────────────────────────────────────────────────────

#include "../../include/common.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct BaCol {
    char name[SV_MAX_NAME_LEN];
    bool skip;      // generata o nascosta: c'è nell'evento ma non si scrive
    bool pk;        // fa parte della chiave primaria
    bool uns;       // UNSIGNED: gli interi non si estendono col segno
} BaCol;

// esegue sql sul database locale; false con il motivo in err
typedef bool (*BaExec)(void* ud, const char* sql, char* err, size_t errn);
// colonne fisiche di db.tbl in ordine (al più max); -1 = la tabella non c'è
typedef int (*BaCols)(void* ud, const char* db, const char* tbl, BaCol* out, int max);

typedef struct BinlogApply BinlogApply;

BinlogApply* ba_new(BaExec exec, BaCols cols, void* ud);
void ba_free(BinlogApply* a);
// un evento intero (intestazione di 19 byte, corpo, CRC32 se il sorgente lo manda).
// 1 = confine di transazione (la posizione si può salvare), 0 = fatto, -1 = errore in err
int ba_event(BinlogApply* a, const uint8_t* ev, uint32_t len, char* err, size_t errn);
const char* ba_file(const BinlogApply* a);
uint64_t ba_pos(const BinlogApply* a);
void ba_set_pos(BinlogApply* a, const char* file, uint64_t pos);
bool ba_in_tx(const BinlogApply* a);     // dentro BEGIN … COMMIT (alla riconnessione: ROLLBACK)
void ba_reset_tx(BinlogApply* a);        // dopo un ROLLBACK fatto da fuori

#endif
