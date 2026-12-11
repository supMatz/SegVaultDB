/*
SCOPO: decompressione gzip (RFC 1952 / deflate RFC 1951) in streaming, senza zlib: serve all'import dei dump
       .sql.gz (P4.6). Memoria fissa (~230 KB: finestra da 32 KB, buffer di lettura, tabelle di Huffman)
       qualunque sia il file; più membri concatenati (gzip a1 a2 > b.gz, pigz) letti di seguito; CRC-32 e
       lunghezza di ogni membro verificati.
*/
#ifndef SV_GUNZIP_H
#define SV_GUNZIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct SvGunzip SvGunzip;

// legge fino a n byte compressi; 0 = fine del file (o errore di lettura, vedi read_error)
typedef size_t (*SvGunzipReadFn)(void* ud, void* buf, size_t n);

// i primi byte di un file gzip (1f 8b 08)
bool sv_is_gzip(const void* p, size_t n);

// NULL se manca memoria
SvGunzip* sv_gunzip_new(SvGunzipReadFn read, void* ud);

// fino a cap byte decompressi in out: > 0 i byte scritti, 0 alla fine, -1 se il file è rovinato o troncato
// (messaggio in sv_gunzip_error)
long sv_gunzip_read(SvGunzip* z, void* out, size_t cap);

long long   sv_gunzip_in_bytes(const SvGunzip* z);      // byte compressi letti finora (per l'avanzamento)
const char* sv_gunzip_error(const SvGunzip* z);         // "" se nessun errore
void        sv_gunzip_free(SvGunzip* z);

#endif
