/*
SCOPO: P4.13, passaggio da XAMPP, Laragon e UniServerZ senza grafica (testabile da solo, tests/test_migrate.c).
       Trova l'installazione, legge i virtual host di Apache e le cartelle della sua cartella web, e le impostazioni
       di php.ini che contano (limiti, errori, fuso orario, estensioni). Applicare il piano aggiunge i siti a
       server.ini per riferimento (nessun file copiato o spostato) e porta le impostazioni nel php.ini di SegVault.
       I database si copiano con il protocollo MySQL (migrate_db.c): dal server dell'installazione, avviato a parte se
       è spento, a un file di dump che l'importatore (P4.6) carica e che resta come copia di sicurezza.
*/
#ifndef SV_MIGRATE_H
#define SV_MIGRATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef enum { MIG_NONE, MIG_XAMPP, MIG_LARAGON, MIG_UNISERVER } MigKind;

typedef struct {
    char name[64];         // nome del sito in SegVault ([a-z0-9-])
    char folder[1024];     // cartella del sito (resta dov'è)
    char host[256];        // ServerName del virtual host ("" per una sottocartella della cartella web)
    bool skip;             // non si aggiunge: il motivo è in why
    char why[96];
} MigSite;

typedef struct { char key[64]; char value[200]; } MigSetting;

typedef struct {
    MigKind    kind;
    char       root[1024];       // cartella dell'installazione
    char       docroot[1024];    // la sua cartella web (htdocs, www)
    char       php_ini[1024];    // il suo php.ini ("" se non trovato)
    MigSite*   sites;
    int        n;
    MigSetting settings[16];
    int        nsettings;
    char       extensions[32][32];   // extension=... attive
    int        nextensions;
} MigPlan;

const char* migrate_kind_name(MigKind k);
// che cosa c'è in root (MIG_NONE se nessuno dei tre)
MigKind migrate_detect(const char* root);
// cartelle note che contengono un'installazione (C:\xampp, /opt/lampp, C:\laragon, C:\UniServerZ...): quante in out
int  migrate_find(char out[][1024], int max);
// legge l'installazione in root; existing_web_dir e existing_ini (anche NULL) servono a segnare i siti che ci sono già
bool migrate_scan(const char* root, const char* existing_web_dir, const char* existing_ini, MigPlan* p, char* err, size_t en);
// aggiunge a server.ini i siti non saltati: quanti, -1 = errore in err (niente scritto)
int  migrate_apply_sites(const MigPlan* p, const char* ini_path, char* err, size_t en);
// impostazioni ed estensioni nel php.ini di destinazione (le righe che ci sono si cambiano, le altre si aggiungono
// in fondo; extension= si attiva solo se la DLL / .so c'è nella cartella ext): quante righe cambiate, -1 = errore
int  migrate_apply_php_ini(const MigPlan* p, const char* target_ini, char* err, size_t en);
// riepilogo leggibile (per la riga di comando e il registro)
void migrate_report(const MigPlan* p, FILE* f);
void migrate_free(MigPlan* p);

typedef struct { int databases, tables, views, routines, triggers, events, failed; long long rows; } MigDbStats;
// tutti i database del server MySQL / MariaDB (tranne quelli di sistema e i nomi in skip) in dump_path, come dump SQL.
// port > 0: un server già acceso su 127.0.0.1:port (p può essere NULL); 0: quello dell'installazione in p, avviato su
// una porta libera se è spento o se la sua porta è di SegVault, e fermato alla fine. Utenti e permessi non si copiano.
// false = errore in err (con st->databases > 0 il file ha comunque quello che si è letto); report (anche NULL): dettagli
bool migrate_pull_databases(const MigPlan* p, int port, const char* user, const char* pw, const char* const* skip, int nskip,
                            const char* dump_path, FILE* report, MigDbStats* st, char* err, size_t en);

#endif
