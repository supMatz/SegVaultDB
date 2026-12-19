#ifndef WAL_H
#define WAL_H

#include "../../include/common.h"
#include "../table/tuple.h"
#include "../storage/buffer_pool.h"
#include "../platform_lock.h"
#include <stdatomic.h>

#define LOG_BEGIN       1
#define LOG_COMMIT      2
#define LOG_ABORT       3
#define LOG_INSERT      4
#define LOG_DELETE      5
#define LOG_UPDATE      6
#define LOG_SAVEPOINT   7
#define LOG_ROLLBACK_TO 8
// modifica di una riga che può cambiare posizione: un solo record con le due posizioni
//   intestazione: page_id / slot della riga vecchia
//   data:     [page_id nuovo: 4 byte][slot nuovo: 2 byte][riga nuova]
//   old_data: riga vecchia
#define LOG_UPDATE_MOVE 9
// record di compensazione (CLR): un passo dell'annullamento di un'altra voce, già deciso, da rifare
// uguale nel recupero (così ROLLBACK e recupero si possono interrompere e riprendere senza duplicare
// righe). intestazione: page_id / slot toccati; data: [offset della voce compensata: 8 byte, -1 =
// passo intermedio][azione: 1 byte, CLR_DELETE / CLR_REVIVE][riga (CLR_REVIVE)]. CLR_REVIVE rimette la
// riga nel suo slot (eliminato): il RID non cambia e lo spazio c'è sempre
#define LOG_CLR        10
#define CLR_DELETE      1
#define CLR_REVIVE      2
#define CLR_REPLACE     3     // (log v2) lo slot vivo riprende la riga data (annullamento di un UPDATE sul posto)
// pagina nuova di una tabella collegata alla catena: page_id = pagina nuova, data = [pagina
// precedente: 4 byte][radice: 4 byte, P1.24] (0 = prima pagina). Le pagine nuove non sono su disco finché non c'è un
// checkpoint: dopo una caduta di corrente il recupero le ricrea e le ricollega
#define LOG_LINK       11
// immagine intera di una pagina (data = i 4096 byte), scritta e resa durevole prima di scrivere la pagina nel
// file dei dati (doppia scrittura): se la scrittura della pagina si interrompe a metà (CRC sbagliato), il
// recupero rimette l'immagine. page_id = la pagina
#define LOG_PAGE_IMAGE 12
// (P1.11) modifica del catalogo (DDL): data = record di catalog_delta (gli oggetti cambiati, ognuno per intero).
// tx = 0, page = 0. Il recupero li rifà in ordine sul catalogo letto dal file e lo salva prima di eliminare il log;
// un checkpoint salva il catalogo intero e non li porta nel log nuovo
#define LOG_CATALOG    13
// (P4.4) istante (data = int64, microsecondi UTC), tx = 0: dopo un LOG_CATALOG, per il ripristino a un istante.
// Anche LOG_COMMIT porta il suo istante nei data (8 byte; vuoto nei log vecchi). Il recupero li ignora
#define LOG_TIME       14
// (P1.24) proprietà delle pagine per gli alberi su disco, tx = 0. Due forme:
//   page = 0:      segno: data = [radice della tabella: 4 byte]; da qui gli alberi della tabella nel catalogo su disco
//                  non descrivono più le righe (scritto prima del LOG_CATALOG che li toglie)
//   page = pagina: annuncio: data = [radice: 4 byte]; la pagina è della tabella (prima del primo record di riga
//                  sulla pagina dopo il segno). Il recupero ne ricava le righe toccate e gli alberi restano buoni
// Anche LOG_LINK porta la radice dopo la pagina precedente (data = [prev: 4][radice: 4]; 4 byte nei log vecchi)
#define LOG_OWNER      15

typedef struct {
    uint32_t page_id;
    uint16_t slot_id;
} SVRID;

// ── formato del log (v2, da SegVault 1.4) ──
// File: intestazione di WAL_HDR byte ("SVWAL2", versione, dimensione della pagina, base, contig, CRC-32C),
// poi i record. Record: len (4) | crc32c (4, dei byte da lsn alla fine) | lsn (8) | type (1) | tx (8) |
// page (4) | slot (2) | dlen (4) | olen (4) | data | old. L'LSN di un record è la sua posizione logica nel
// log, che non torna mai indietro: i record da contig in poi hanno lsn = base + (posizione - contig);
// quelli fra l'intestazione e contig sono "portati" da un checkpoint (record delle transazioni ancora
// aperte), con il loro LSN di prima. Un record troncato o con il CRC sbagliato in fondo è la fine del log
// (scrittura interrotta); un record danneggiato seguito da record validi è un log danneggiato: il recupero
// si ferma e lo dice, non applica mai niente di sbagliato. I log del formato v1 (intestazione di 23 byte,
// nessun CRC) si leggono ancora per il recupero.
#define WAL_HDR       48
#define WAL_REC_HDR   39

typedef struct {
    int      fd;
    char     path[512];
    int      ver;           // 2 (1 solo per un log vecchio riaperto dal recupero)
    int64_t  base;          // LSN del primo record contiguo
    int64_t  contig;        // posizione nel file del primo record contiguo
    int64_t  fsize;         // byte nel file (il buffer e la scrittura in corso esclusi)
    int64_t  last_lsn;      // LSN dell'ultimo record scritto
    int64_t  synced_lsn;    // fin qui il log è su disco (ultimo fsync riuscito)
    uint64_t sequence;
    uint64_t checkpoints;   // checkpoint eseguiti in questa sessione
    uint8_t* buf;           // voci non ancora scritte nel file (una write per gruppo, non per riga)
    size_t   blen, bcap;
    // (P1.23) wal_write_buffer_at scrive fuori dal mutex: il buffer pieno passa a chi scrive (inflight byte, già
    // dopo fsize) e le corsie appendono intanto in spare, che diventa il buffer; una scrittura alla volta (cv)
    uint8_t* spare;
    size_t   inflight;
    SvCond   cv;
    _Atomic int64_t end;    // fsize + inflight + blen, letto senza mutex (wal_bytes)
    _Atomic int writing;    // inflight != 0, letto senza mutex: chi aspetta quella scrittura gira un poco prima di dormire
    bool     failed;        // una scrittura o un fsync del log non è riuscito: niente più scritture
    _Atomic bool unsynced;  // voci scritte (nel file o nel buffer) dopo l'ultimo fsync; letto senza mutex come indizio
    // copia in memoria degli ultimi byte scritti nel file ([tpos, tpos + tlen), valida se finisce a fsize): il
    // ROLLBACK di una transazione piccola legge i suoi record da qui invece di riaprire e rileggere il file
    uint8_t* tail;
    size_t   tlen, tcap;
    int64_t  tpos;
    // (P1.23) le corsie di scrittura scrivono nel log insieme: wal_write, wal_write_buffer (la write fuori), wal_flush
    // (l'fsync fuori), wal_size e wal_note_synced lo prendono. Checkpoint, recupero e annullamento girano col motore in esclusiva
    SvMutex  mx;
} WAL;

WAL* wal_create(const char* path);
int  wal_write(WAL* wal, uint8_t type, uint64_t tx_id, uint32_t page_id,
               SVRID rid, const uint8_t* data, uint32_t data_len,
               const uint8_t* old_data, uint32_t old_data_len);
// come wal_write; lsn_out (se non NULL) = LSN del record scritto (wal->last_lsn non è affidabile con più scrittori)
int  wal_write_at(WAL* wal, uint8_t type, uint64_t tx_id, uint32_t page_id,
                  SVRID rid, const uint8_t* data, uint32_t data_len,
                  const uint8_t* old_data, uint32_t old_data_len, int64_t* lsn_out);
int  wal_flush(WAL* wal);            // scrive il buffer e fa fsync (COMMIT)
int  wal_write_buffer(WAL* wal);     // scrive il buffer senza fsync (fine statement, prima di una pagina)
// come wal_write_buffer; fpos_out = byte nel file dopo la scrittura (il punto da rendere durevole: group commit)
int  wal_write_buffer_at(WAL* wal, int64_t* fpos_out);
// il file del log è su disco fino al byte fpos (un fsync fatto da altri, group commit): synced_lsn e unsynced
void wal_note_synced(WAL* wal, int64_t fpos);
// recupero dopo un arresto anomalo: rifà tutte le voci, annulla le transazioni senza COMMIT né ABORT,
// porta il file dei dati su disco e solo allora elimina il log. SV_OK, oppure un errore (il log resta:
// nessun dato perso, il prossimo avvio riprova); il motivo in err
int  wal_recovery(const char* log_path, const char* db_path, const char* cat_path, char* err, size_t errn);
// (P1.24) alberi su disco ancora buoni dopo il recupero: per ogni tabella segnata (LOG_OWNER) le righe toccate dopo
// il segno, con la riga che c'era al checkpoint (old NULL = nessuna). L'apertura rimette gli alberi di base (catalogo
// del file prima dei LOG_CATALOG) come indici pigri e li corregge con quelle righe. NULL = nessuna
typedef struct { uint32_t page; uint16_t slot; uint32_t olen; uint8_t* old; } WalTouched;
typedef struct { char db[SV_MAX_NAME_LEN]; const TableSchema* base; WalTouched* t; int n; } WalTreeFix;
typedef struct { Catalog* base; WalTreeFix* fix; int n; } WalTrees;
const WalTrees* wal_recovery_trees(void);
void wal_recovery_trees_free(void);
// annulla le voci della transazione (dall'offset 'from' del log: ROLLBACK TO; 0 = tutte). Ogni passo
// è registrato come CLR in wal (con fsync) prima di scrivere le pagine, che poi vanno su disco (fsync):
// al ritorno con SV_OK l'annullamento è definitivo. Il log va scritto (wal_flush) prima di chiamarla.
// pages / npages (se non NULL): le pagine scritte dall'annullamento (da togliere dalla cache), malloc'd
int  wal_undo_tx(WAL* wal, const char* db_path, uint64_t tx_id);
int  wal_undo_tx_from(WAL* wal, const char* db_path, uint64_t tx_id, int64_t from, uint32_t** pages, int* npages);
// la stessa cosa sulle pagine della cache (ROLLBACK / ROLLBACK TO a motore acceso, log v2): ogni passo è un CLR nel
// buffer del log e una modifica della pagina in memoria (con il suo LSN); niente flush, niente fsync. Se il processo
// cade prima del COMMIT di un'altra cosa, il recupero rifà i CLR e finisce l'annullamento. pages: le pagine cambiate
int  wal_undo_tx_cache(WAL* wal, BufferPool* bp, uint64_t tx_id, int64_t from, uint32_t** pages, int* npages);
// LSN del prossimo record (fine logica del log, buffer compreso): le posizioni salvate (BEGIN, savepoint)
int64_t wal_size(WAL* wal);
// byte occupati davvero dal log (file + buffer): per decidere quando fare un checkpoint
int64_t wal_bytes(WAL* wal);
// svuota il log (checkpoint: da chiamare solo con tutte le pagine già su disco e nessuna
// transazione aperta). L'LSN continua da dove era
int  wal_truncate(WAL* wal);
// checkpoint con transazioni aperte (pagine già su disco): il log viene riscritto con i soli record delle
// transazioni active[0..n) (servono per annullarle), così si accorcia anche se una transazione resta aperta
// per ore. n == 0: come wal_truncate. Un errore lascia il log com'era
int  wal_checkpoint_keep(WAL* wal, const uint64_t* active, int n);
// LSN iniziale di un log nuovo (dal file dei dati: le pagine hanno LSN più bassi)
void wal_set_initial_lsn(int64_t lsn);
// fine del log dopo l'ultimo wal_recovery (LSN del record successivo; 0 = nessun log v2): il log nuovo riparte
// da qui, così ogni pagina su disco ha un LSN minore dei record nuovi
int64_t wal_recovery_end_lsn(void);
// immagine della pagina nel log (senza fsync): prima di scriverla nel file dei dati, poi wal_flush
struct Page;
int  wal_log_page_image(WAL* wal, const void* page);
void wal_destroy(WAL* wal);

// ── archivio del log (P4.4) ──
// cartella dell'archivio (NULL o "" = spento) e limite in byte (0 = nessuno; i segmenti più vecchi vanno via)
void wal_set_archive(const char* dir, int64_t max_bytes);
const char* wal_archive_dir(void);           // NULL = spento
int64_t wal_archive_max(void);               // limite in byte (0 = spento)
// copia nell'archivio i record del log in path (prima di eliminarlo: arresto pulito)
void wal_archive_file(const char* path);
typedef struct { int64_t base, size; } WalSeg;
// segmenti dell'archivio in ordine di LSN (malloc'd), quanti sono; -1 = cartella non leggibile
int  wal_archive_list(const char* dir, WalSeg** out);
// log unico da LSN from (un backup) fino all'ultimo COMMIT / LOG_TIME con istante <= until_us, in out_path:
// il recupero lo rifà sopra i file del backup. SV_OK, oppure un errore in err (out_path rimosso)
int  wal_archive_build(const char* dir, int64_t from, int64_t until_us, const char* out_path, char* err, size_t errn);

#endif
