#ifndef HEAP_H
#define HEAP_H

#include "../../include/common.h"
#include "../storage/buffer_pool.h"
#include "../catalog/schema.h"
#include "tuple.h"

// Le pagine di una tabella formano una catena (page_next) a partire da root_page_id:
// non sono contigue nel file, perché più tabelle crescono alternandosi.
typedef struct HeapMeta HeapMeta;   // free-space map della tabella (in memoria, vedi heap.c)

typedef struct {
    BufferPool* bp;
    HeapMeta*   meta;          // NULL = mappa non disponibile (si percorre la catena)
    uint32_t    root_page_id;
    uint32_t    num_pages;     // aggiornato da heap_open/heap_insert (salvato nel catalogo)
    uint32_t    last_page_id;  // ultima pagina della catena
} HeapFile;

HeapFile* heap_open(BufferPool* bp, uint32_t root_page_id, uint32_t num_pages);
// dopo un annullamento sulle pagine della cache: lo spazio libero di quelle pagine si rilegge (la mappa resta)
void heap_meta_refresh(BufferPool* bp, const uint32_t* pids, int n);
// solo per heap_get (letture per RID, P1.6): niente mappa dello spazio libero, nessuna pagina letta all'apertura.
// Non usarlo per inserire né per scandire la tabella
HeapFile* heap_open_read(BufferPool* bp, uint32_t root_page_id, uint32_t num_pages);
// ultima pagina nota della catena (P1.15): suggerimento dal catalogo all'avvio, perché la prima scrittura dopo un
// riavvio non legga tutta la tabella per costruire la mappa dello spazio libero. heap_tail_of: quella da salvare
// (dalla mappa, o il suggerimento non ancora usato; 0 = ignota). heap_tail_forget: catena liberata
void     heap_tail_hint(BufferPool* bp, uint32_t root, uint32_t tail);
void     heap_tail_forget(BufferPool* bp, uint32_t root);
uint32_t heap_tail_of(BufferPool* bp, uint32_t root);
void     heap_tail_reset(void);
int heap_insert(HeapFile* hf, Tuple* t, TableSchema* schema, RID* out_rid);
// come heap_insert; *keep = la riga serializzata scritta nella pagina (da liberare), NULL per le righe grandi
int heap_insert_keep(HeapFile* hf, Tuple* t, TableSchema* schema, RID* out_rid, uint8_t** keep, size_t* keeplen);
Tuple* heap_get(HeapFile* hf, RID rid, TableSchema* schema);
int heap_delete(HeapFile* hf, RID rid);
int heap_update(HeapFile* hf, RID rid, Tuple* t, TableSchema* schema, RID* out_new_rid);  // la riga può cambiare posizione

typedef struct {
    HeapFile* hf;
    TableSchema* schema;
    uint32_t current_page;
    uint16_t current_slot;
    uint32_t pages_seen;
    uint32_t ra_end;       // lettura anticipata: pagine fino a qui già chieste (bp_prefetch)
    Page* page;            // pagina corrente, pinnata finché la scansione è su di essa
    bool done;
    uint8_t* ovbuf;        // riga grande ricomposta dalle pagine di overflow (fino alla riga seguente)
    const struct HeapSnapshot* snap;   // versione confermata da leggere (MVCC), NULL = le righe come sono
    int extra_i;           // righe cancellate dalla transazione già restituite in fondo alla scansione
    // versione confermata per posizione (snap->page_orgs): le righe confermate cambiate della pagina corrente, al loro posto
    struct HeapOrg* orgs;
    int norgs, caporgs, org_i;
    bool yieldable;        // può cedere il motore fra una pagina e l'altra (heap_scan_allow_yield)
} HeapScan;

// riga confermata cambiata, al suo posto d'origine (versione confermata per posizione)
// keep_cur: anche la riga che ora è in quello slot si legge (una riga nuova di chi legge dove ce n'era una cancellata)
typedef struct HeapOrg { uint16_t slot; uint32_t len; const uint8_t* data; bool keep_cur; } HeapOrg;

// Versione confermata di una tabella per chi legge mentre un'altra transazione la sta modificando
// (letture che non aspettano le scritture): le righe nuove non confermate si nascondono, quelle
// modificate tornano alla versione di prima, quelle cancellate si aggiungono in fondo. I dati sono righe
// serializzate (tuple_serialize). Attiva solo per il thread che la imposta.
typedef struct HeapSnapshot {
    uint32_t  root;               // la tabella (prima pagina)
    RID*      hide;  int nhide;   // righe da nascondere (ordinate)
    RID*      repl_rid;           // righe da sostituire (ordinate) con repl[i] / repl_len[i]
    uint8_t** repl;  size_t* repl_len; int nrepl;
    uint8_t** extra; size_t* extra_len; int nextra;
    // P1.17 fase 2: versione confermata incrementale (inc != NULL): le ricerche passano dalle funzioni, hide / repl /
    // extra non si usano (nextra resta il numero delle righe cancellate). find: 0 = riga com'è, -1 = nascosta (nuova),
    // 1 = sostituita da *data. key_rows: righe cambiate la cui versione confermata ha quella chiave nella colonna
    const void* inc;
    int  (*find)(const void* inc, RID r, const uint8_t** data, size_t* len);
    const uint8_t* (*extra_at)(const void* inc, int k, size_t* len);
    int  (*key_rows)(const void* inc, const TableSchema* ts, int col, const char* key,
                     void (*cb)(void* ctx, RID rid, const uint8_t* data, size_t len), void* ctx);
    // P1.17 fase 2, passo B: le scansioni mettono le righe confermate cambiate al loro posto d'origine (pagina, slot)
    // invece che in fondo, e nascondono ogni posizione cambiata (find != 0). Così una scansione che cede il motore a
    // metà (le pagine già lette restano lette) non perde né ripete righe spostate o cancellate dopo. page_orgs: le
    // righe confermate cambiate con origine nella pagina, fino a max in out; ritorna quante sono (anche oltre max)
    int  (*page_orgs)(const void* inc, uint32_t page, HeapOrg* out, int max);
} HeapSnapshot;
// stato di una riga nella versione confermata (0 com'è, -1 nascosta, 1 sostituita da *data / *len)
int heap_snapshot_lookup(const HeapSnapshot* sn, RID r, const uint8_t** data, size_t* len);
void heap_snapshot_set(const HeapSnapshot* snaps, int n);   // NULL, 0 = nessuna
bool heap_snapshot_active(uint32_t root);
const HeapSnapshot* heap_snapshot_of(uint32_t root);        // NULL = nessuna versione confermata per la tabella
// P1.17 fase 2, passo B: chiamata da una scansione prima di passare alla pagina successiva (nessuna pagina tenuta):
// la lettura può cedere il motore agli scrittori e aggiornare scan->snap. Per thread, NULL = nessuna
void heap_set_page_hook(void (*fn)(HeapScan* scan));
// la scansione è della query principale (nessun'altra lettura aperta la contiene): l'aggancio delle pagine la può
// fermare per cedere il motore, ma solo se è l'unica scansione così aperta nel thread
void heap_scan_allow_yield(HeapScan* scan);
// lettura multipla (P1.17): dopo una cessione ogni tabella letta dallo statement va letta nella versione del suo
// inizio, anche quelle che non avevano una versione confermata. fn costruisce e installa quella della tabella con
// quella radice (NULL = nessuna). Per thread, NULL = nessun risolutore
void heap_set_snapshot_resolver(const HeapSnapshot* (*fn)(uint32_t root));

// letture per RID in sequenza (indice, intervallo): la pagina resta fissata finché la riga seguente è sulla stessa
// (prima un bp_fetch / bp_unpin per riga). heap_keep_release alla fine
typedef struct { uint32_t pid; Page* p; } HeapKeep;
Tuple* heap_get_kept(HeapFile* hf, RID rid, TableSchema* schema, HeapKeep* k);
void   heap_keep_release(HeapFile* hf, HeapKeep* k);
// la riga grezza per RID (stessa pagina fissata di heap_get_kept): puntatore valido fino alla prossima chiamata con
// k (o al rilascio); una riga grande è ricomposta in *own (da liberare); con la versione confermata attiva, quella.
// NULL = riga assente (cancellata, o nuova e non confermata per chi legge la versione confermata)
const uint8_t* heap_row_kept(HeapFile* hf, RID rid, HeapKeep* k, size_t* len, uint8_t** own);
HeapScan* heap_scan_open(HeapFile* hf, TableSchema* schema);
Tuple* heap_scan_next(HeapScan* scan, RID* out_rid);
// riga successiva senza deserializzarla: puntatore dentro la pagina, valido fino alla chiamata seguente
// (le righe grandi sono ricomposte dalle pagine di overflow: vedi overflow.h)
long long heap_scan_count(HeapScan* scan);   // COUNT(*) per pagina; -1 = usare la scansione normale
const uint8_t* heap_scan_next_raw(HeapScan* scan, RID* out_rid, size_t* out_len);

// scarta le free-space map (da chiamare quando le pagine cambiano fuori da heap.c: ROLLBACK)
void heap_cache_clear(void);
// VACUUM: segna nella bitmap le pagine di overflow usate dalle righe della tabella
#include <stdatomic.h>
// pagine abbandonate dall'ultimo VACUUM (catene di overflow di righe eliminate o sostituite, tabelle
// eliminate): fanno partire un VACUUM automatico
extern atomic_int g_sv_abandoned_pages;
// se non NULL, heap_mark_overflow vi segna anche le pagine della catena della tabella (VACUUM)
extern uint8_t* heap_pages_bitmap;
void heap_mark_overflow(HeapFile* hf, uint8_t* bitmap, uint32_t nbits);
void heap_cache_forget(BufferPool* bp, uint32_t root_page_id);

// != 0: le scansioni in corso terminano subito (cancellazione di una SELECT dalla GUI).
// Viene attivato solo durante le query in sola lettura, mai a metà di una modifica.
#include <stdatomic.h>
extern atomic_int g_sv_scan_cancel;
// P1.23: il thread sta eseguendo una scrittura in corsia (db_session_write, più scrittori su tabelle diverse insieme).
// In corsia ciò che la corsia non sa fare in parallelo (riga che non resta nel suo slot, catene di overflow, pagina
// con modifiche aperte, più righe) non tocca nulla: alza g_lane_bail e lo statement si rifà nella via esclusiva
extern _Thread_local bool g_lane;
extern _Thread_local bool g_lane_bail;
// scadenza delle letture di questo thread (ms di sv_get_time_ms, 0 = nessuna)
void sv_scan_set_deadline(double deadline_ms);
// la lettura in corso va interrotta? (annullamento globale o scadenza del thread)
bool sv_scan_cancelled(void);
// come sopra, ma dopo la scansione: fra due righe già caricate prima cede il motore agli scrittori in attesa. Non cede se il
// thread ha ancora una scansione aperta.
// shortcut: un join a blocchi tiene aperta la sua scansione e cede solo fra due pagine; se un blocco arriva a durare
// secondi, fissare la pagina corrente e cedere anche lì
bool sv_yield_cancelled(bool may_yield);
bool sv_cancel_now(void);         // annullamento o scadenza, controllati subito (attese: SLEEP)
// flag di annullamento della connessione di questo thread (KILL QUERY id): le scansioni lo guardano anche
void sv_scan_set_cancel(atomic_int* flag);
// solo il flag di questo thread (non quello globale della GUI): per le attese di un lock
bool sv_thread_cancelled(void);
void sv_scan_abort(const char* why);   // statement già fallito con questo errore: le scansioni si fermano (NULL = no)
const char* sv_scan_abort_why(void);   // errore che ha fermato le scansioni (NULL = nessuno)
void heap_scan_close(HeapScan* scan);

// Una scansione di questo thread ha trovato una pagina illeggibile o danneggiata, una catena di overflow
// rotta o una riga che non si decodifica: lo statement deve fallire, mai finire con meno righe.
// heap_damage: true se è successo dall'ultimo heap_damage_clear (messaggio in msg)
void heap_damage_clear(void);
bool heap_damage(char* msg, size_t n);
// una pagina (anche non di heap: indici su disco) è illeggibile: lo statement in corso fallisce
void heap_damage_note(uint32_t page, const char* what);

// catene di overflow abbandonate (P1.5): first = prima pagina, total = byte della riga
void heap_set_abandon_hook(void (*hook)(uint32_t first, uint32_t total));
// P1.18: guard(pid) = la pagina ha modifiche aperte di un'altra transazione: nessuno spazio nuovo occupato lì
void heap_set_page_guard(bool (*guard)(uint32_t pid));
void heap_chain_abandoned(uint32_t first, uint32_t total);

#endif
