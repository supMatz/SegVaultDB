/*
SCOPO: lock delle tabelle per le transazioni concorrenti (locking a due fasi stretto).
       Ogni proprietario (una sessione) prende lock S (lettura) o X (scrittura) sulle tabelle che
       uno statement tocca; in una transazione li tiene fino a COMMIT / ROLLBACK. Più transazioni
       restano aperte insieme finché toccano tabelle diverse o solo leggono le stesse; chi trova una
       tabella occupata aspetta in coda (FIFO, vedi db_api.c), e un ciclo di attese è un deadlock.
       Una SELECT semplice dentro una transazione non tiene il suo lock S oltre lo statement (legge
       l'ultima versione confermata: READ COMMITTED); FOR SHARE / FOR UPDATE lo tengono fino a COMMIT.
       Il gestore è indipendente dal lock del motore: le attese avvengono senza tenerlo.
*/
#ifndef SV_LOCKS_H
#define SV_LOCKS_H

#include <stdbool.h>
#include <stdint.h>
#include "../../include/common.h"

// modi (bit): S lettura, X scrittura, IX intenzione di scrivere alcune righe (P1.18: sulla tabella, con un lock X
// per ogni riga toccata, voce "tabella\x1f<hash della chiave>"). IX è compatibile con IX, non con S né con X.
#define LK_S  1
#define LK_X  2
#define LK_IX 4
#define LK_IS 8       // intenzione di leggere alcune righe (P1.18: padre di una chiave esterna): in conflitto solo con X
#define LK_NAME_MAX (SV_MAX_NAME_LEN + 32)   // nome di una voce: tabella (fino a 192 byte) + separatore + hash della chiave

typedef struct {
    int     db;            // indice del database nel catalogo
    char    table[LK_NAME_MAX];   // nome in minuscolo (o tabella\x1f<hash>: una riga, P1.18)
    uint8_t mode;          // LK_S / LK_X / LK_IX
} LkReq;

enum { LK_GRANTED = 0, LK_WAIT = 1, LK_DEADLOCK = 2 };

void lk_init(void);
// tutti i lock richiesti o nessuno. LK_WAIT: occupati da altri (registra l'attesa per il rilevamento
// dei deadlock); LK_DEADLOCK: aspettare chiuderebbe un ciclo
int  lk_acquire(const void* owner, const LkReq* req, int n);
// come lk_acquire ma senza registrare attese (letture in parallelo): true se presi
bool lk_try(const void* owner, const LkReq* req, int n);
void lk_cancel_wait(const void* owner);   // non aspetta più
void lk_release_all(const void* owner);
// rilascia solo i lock di owner su queste voci (quelli presi con lk_try da chi non ne tiene altri): niente scansione
// di tutta la tabella dei lock, che con molti lock di riga di altre transazioni costa a ogni statement
void lk_release(const void* owner, const LkReq* req, int n);
void lk_reset(void);                       // arresto del motore: nessun lock resta (di nessuna sessione)
// lock con nome (GET_LOCK / RELEASE_LOCK di MySQL, AUD-8): per sessione, rientranti, indipendenti dalle transazioni;
// restano fino a RELEASE_LOCK o alla fine della sessione. Un rilascio cambia lk_seq (sveglia chi aspetta)
int  lk_named_get(const void* owner, const char* name);       // 1 preso, 0 di un'altra sessione, -1 nome non valido
int  lk_named_release(const void* owner, const char* name);   // 1 rilasciato, 0 di un'altra sessione, -1 non esiste
const void* lk_named_holder(const char* name);                // NULL = libero
int  lk_named_release_all(const void* owner);                 // quanti ne ha rilasciati (con le ripetizioni)
void lk_stats(unsigned long long* waits, unsigned long long* deadlocks);   // attese iniziate, deadlock trovati
int  lk_count(const void* owner);         // lock tenuti (diagnostica, test)
// proprietario che tiene un lock in conflitto con req (per i messaggi), NULL se nessuno
const void* lk_blocker(const void* owner, const LkReq* req, int n);
// chi (diverso da except) tiene la tabella in modo esclusivo, NULL se nessuno
const void* lk_x_holder(int db, const char* table, const void* except);
// chi (diverso da except) tiene la voce in un modo in conflitto con mode: fino a max in out, ritorna quanti sono
int lk_holders(int db, const char* table, const void* except, uint8_t mode, const void** out, int max);
// P1.17: qualcuno tiene una di queste voci in un modo in conflitto (solo controllo, niente preso): le letture in
// parallelo col motore in lettura, dove nessun titolare nuovo può comparire
bool lk_conflicts(const LkReq* req, int n);
// il modo coperto: held copre req (X copre tutto; S+IX copre S e IX)
bool lk_covers(uint8_t held, uint8_t req);
// modo con cui owner tiene già ognuno dei lock req (0 = no), prima di uno statement
void lk_modes(const void* owner, const LkReq* req, int n, uint8_t* out);
// fine di una lettura semplice in una transazione: lascia i lock S presi da questo statement
// (prior[i] == 0), tiene quelli che aveva prima, gli X e il lock globale ("*")
void lk_release_reads(const void* owner, const LkReq* req, int n, const uint8_t* prior);
// attesa senza polling: lk_seq prima di provare, poi lk_wait_change dorme finché un lock viene
// rilasciato (o lk_notify, o max_ms). true se qualcosa è cambiato
unsigned long long lk_seq(void);
bool lk_wait_change(unsigned long long seen, int max_ms);
// una sessione è uscita dal motore: sveglia chi aspetta di entrare (contatore separato da quello dei lock)
void lk_notify(void);
unsigned long long lk_sess_seq(void);
bool lk_wait_sess(unsigned long long seen, int max_ms);

// group commit (P1.20): posizioni nel file del log. gc_init / gc_release col motore in esclusiva (avvio, file del
// log riscritto da un checkpoint, dopo gc_hold); gc_note_written dopo aver scritto un COMMIT nel file (torna
// l'epoca da passare a gc_wait); gc_wait fuori dal motore: true quando il log è su disco fino a target (un solo
// fsync per gruppo, fatto da chi arriva per primo con sync_fn), false se un fsync è fallito
void     gc_init(int fd, int64_t pos);
uint64_t gc_note_written(int64_t pos);
void     gc_note_synced(int64_t pos);
void     gc_hold(void);
void     gc_release(int fd, int64_t pos);
bool     gc_wait(int64_t target, uint64_t epoch, int (*sync_fn)(int fd));
void     gc_stats(unsigned long long* fsyncs, unsigned long long* waits);

// P4.1: un thread di sfondo del motore (il pianificatore degli eventi) e la sua attesa: bg_wait dorme fino a ms o a
// bg_wake (un bg_wake arrivato prima dell'attesa non si perde)
typedef struct BgThread BgThread;
BgThread* bg_thread_start(void (*fn)(void* arg), void* arg);   // NULL se non riesce
void      bg_thread_join(BgThread* t);                          // attende la fine e libera
void      bg_wait(int ms);
void      bg_wake(void);

#endif
