/*
SCOPO: processi dei progetti tenuti in vita dal server (P4.10): dev server (npm run dev, Vite, Next.js), worker
       (php artisan queue:work), scheduler. Ognuno parte con il suo sito, la sua uscita va nel registro del server,
       se esce viene riavviato (attese crescenti: 1, 2, 4 ... 30 s), e quando il server si ferma si ferma con tutti i
       processi che ha creato (gruppo di processi su POSIX, Job Object su Windows). Nessuna dipendenza.
*/
#ifndef SV_PROCS_H
#define SV_PROCS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct ProcSup ProcSup;

// out(ud, nome, riga): una riga di uscita del processo (senza a capo), o un evento ("started", "exited 1", ...)
typedef void (*ProcLog)(void* ud, const char* name, const char* line, bool event);

ProcSup* procs_create(ProcLog out, void* ud);
// avvia (se non c'è già un processo con la stessa chiave) command con la shell del sistema (/bin/sh -c, cmd /c) nella
// cartella cwd; port > 0: anche nella variabile PORT. true se è registrato (anche se l'avvio è fallito: si riprova)
bool procs_ensure(ProcSup* p, const char* key, const char* name, const char* command, const char* cwd, int port);
// da chiamare spesso (il ciclo del server, 5 volte al secondo): legge l'uscita, si accorge delle uscite, riavvia
void procs_tick(ProcSup* p);
int  procs_count(ProcSup* p);                     // processi registrati
int  procs_restarts(ProcSup* p, const char* key); // riavvii di quel processo (-1 se non c'è)
int  procs_pid(ProcSup* p, const char* key);      // pid attuale (0 se non gira)
// ferma quel processo (e i suoi figli) e lo toglie: non riparte più. false se la chiave non c'è
bool procs_stop(ProcSup* p, const char* key);
// ferma tutti i processi (e i loro figli) e libera
void procs_free(ProcSup* p);

// cloudflared: SEGVAULT_CLOUDFLARED, poi il PATH, poi la copia scaricata dall'app (sv_cloudflared_local); false se manca
bool      sv_cloudflared_find(char* out, size_t n);
void      sv_cloudflared_local(char* out, size_t n);   // ~/.local/share/segvault/cloudflared, %LOCALAPPDATA%\SegVault\cloudflared.exe

#endif
