/*
SCOPO: scheda "Sites" del pannello Server: una scheda grafica per sito (aprire nel browser, cartella, richieste,
       versione di PHP, copia dell'indirizzo e della password del database, rimozione dall'elenco) e la procedura
       "New site" in tre passi (modello offline, nome e impostazioni, database). La logica sta in src/app/sites.c;
       le operazioni che scrivono (creazione, PHP, rimozione) le esegue la finestra in un thread con
       sites_view_apply (ui_call), poi sites_view_done.
*/
#ifndef SV_SITES_VIEW_H
#define SV_SITES_VIEW_H

#include <stdbool.h>
#include <stdint.h>
#include "../platform/platform.h"

typedef struct SitesView SitesView;

typedef enum { SA_NONE, SA_REDRAW, SA_OPEN_URL, SA_OPEN_FOLDER, SA_SHOW_REQUESTS, SA_COPY, SA_APPLY,
               SA_OPEN_LINK, SA_SHARE } SitesActionKind;   // SA_OPEN_LINK: pagina esterna (download), senza avviare il server;
                                                           // SA_SHARE: tunnel pubblico verso il sito arg ("" = chiuderlo)
typedef struct { SitesActionKind kind; char arg[1100]; } SitesAction;   // arg: URL, cartella, nome del sito, testo

typedef struct {                       // ambiente del pannello per elenco e procedura
    const char*        web_dir;        // cartella web impostata ("" = nessuna)
    const char*        default_web_dir;// proposta della procedura quando non ce n'è una
    const char*        ini_path;       // server.ini
    int                port, https_port, mysql_port;   // https_port 0 = HTTPS spento
    bool               php_on, mysql_on;
    bool               have_composer;  // composer nel PATH (modello Laravel)
    const char* const* php_versions;   // versioni installate oltre la predefinita
    int                n_php;
    const char*        php_cgi;        // php-cgi scelto a mano ("" o NULL = cercato): l'import vi porta le impostazioni
    bool               have_php;       // un php-cgi c'è (altrimenti la scheda lo dice e propone di prenderlo)
    bool               have_editor;    // VS Code (o VSCodium) nel PATH: voce "Open in VS Code"
    bool               have_npm;       // npm nel PATH (modelli Next.js e SvelteKit)
} SitesEnv;

typedef struct {                       // cosa il pannello deve fare dopo sites_view_apply
    bool restart;                      // server.ini cambiato (o PHP / MySQL da accendere)
    bool php_on, mysql_on;             // da accendere
    char web_dir[1024];                // cartella web da impostare ("" = invariata)
    bool rescan;                       // PHP appena scaricato: rileggere le versioni installate
} SitesApplied;

SitesView*  sites_view_create(PlatformWindow* win);
void        sites_view_destroy(SitesView* v);
void        sites_view_reload(SitesView* v, const SitesEnv* env);   // rilegge i siti
void        sites_view_draw(SitesView* v, Rect area);               // le schede nell'area
void        sites_view_draw_overlay(SitesView* v, int W, int H);    // menu e procedura sopra tutto
bool        sites_view_modal(const SitesView* v);                   // procedura o menu aperti: gli eventi vanno qui
SitesAction sites_view_event(SitesView* v, sEvent* evt);
bool        sites_view_apply(SitesView* v, char* err, size_t en);   // da un thread: niente widget
void        sites_view_done(SitesView* v, bool ok, const char* msg);
void        sites_view_applied(const SitesView* v, SitesApplied* out);
void        sites_view_status(SitesView* v, const char* msg, bool err);   // riga di stato sopra le schede
bool        sites_view_tick(SitesView* v, uint64_t now_ms);
// U6: quale sito è condiviso e a quale indirizzo pubblico ("" = nessuno / non ancora); true se è cambiato
bool        sites_view_share(SitesView* v, const char* site, const char* url);
// cloudflared scaricato in sottofondo: il sito il cui tunnel va aperto ora (una volta sola)
bool        sites_view_take_share(SitesView* v, char* site, size_t n);
// comandi dalla barra dei menu del pannello server
typedef enum { SVC_NEW_SITE, SVC_IMPORT, SVC_TOOLS, SVC_GET_PHP, SVC_RECHECK } SitesCommand;
SitesAction sites_view_command(SitesView* v, SitesCommand c);

#endif
