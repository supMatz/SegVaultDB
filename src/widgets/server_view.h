/*
SCOPO: le due schermate della GUI oltre all'editor SQL.
       - StartScreen: all'avvio si sceglie se usare l'editor SQL o avviare il server API
       - ServerPanel: il server HTTP/JSON (src/server) dentro l'app, con stato, indirizzi,
         token, opzioni e registro delle richieste in tempo reale

       Server ed editor non sono attivi insieme: il motore ha un solo stato di sessione
       (database corrente, transazione aperta) e lo condividerebbero.
*/
#ifndef SERVER_VIEW_H
#define SERVER_VIEW_H

#include "../platform/platform.h"

typedef enum { VIEW_NONE = 0, VIEW_REDRAW, VIEW_OPEN_EDITOR, VIEW_OPEN_SERVER, VIEW_SITES_APPLY } ViewAction;

// ── schermata iniziale ──
typedef struct {
    int  hover;          // scheda sotto il mouse (-1 = nessuna)
    int  focus;          // scheda scelta con la tastiera
    bool remember;       // "ricorda la scelta"
    int  mx, my;
    Rect cards[2], remember_box;
} StartScreen;

void       start_screen_draw(StartScreen* s, PlatformWindow* win, int w, int h, const char* data_dir);
ViewAction start_screen_event(StartScreen* s, const sEvent* evt);

// ── pannello del server ──
typedef struct ServerPanel ServerPanel;

ServerPanel* server_panel_create(PlatformWindow* win);
void         server_panel_destroy(ServerPanel* p);      // ferma il server se è attivo
void         server_panel_set_paths(ServerPanel* p, const char* data_dir, const char* settings_path);
bool         server_panel_start(ServerPanel* p);        // false: il motivo è mostrato nel pannello
void         server_panel_stop(ServerPanel* p);
bool         server_panel_running(const ServerPanel* p);
const char*  server_panel_dashboard_url(const ServerPanel* p);   // "" se il server è fermo
void         server_panel_draw(ServerPanel* p, int w, int h);
ViewAction   server_panel_event(ServerPanel* p, sEvent* evt);
bool         server_panel_tick(ServerPanel* p, uint64_t now_ms);   // true se serve ridisegnare
// AS2: stato per la chat dell'assistente (servizi, porte, errore, richieste fallite); mai token, password o link admin
void         server_panel_context(const ServerPanel* p, char* out, size_t n);
// scheda dei siti: VIEW_SITES_APPLY = la finestra esegue sites_view_apply in un thread (ui_call), poi sites_view_done
// e server_panel_after_sites
struct SitesView* server_panel_sites(ServerPanel* p);
void         server_panel_after_sites(ServerPanel* p);

// barra dei menu della finestra in modalità server: il pannello si disegna sotto `top` pixel; i comandi fanno
// quello che fanno i controlli del pannello
void         server_panel_set_top(ServerPanel* p, int top);
// larghezza della sidebar (0 = predefinita) e gruppi chiusi (bit), salvati con la sessione dell'app
void         server_panel_get_layout(ServerPanel* p, int* side_w, int* closed);
void         server_panel_set_layout(ServerPanel* p, int side_w, int closed);
typedef enum {
    SC_TOGGLE, SC_RESTART, SC_COPY_URL, SC_COPY_LAN, SC_COPY_MYSQL, SC_COPY_TOKEN, SC_COPY_ROOTPW,
    SC_OPEN_SITE, SC_OPEN_HTTPS, SC_OPEN_DASH, SC_OPEN_MAIL, SC_EDIT_PHPINI, SC_TRUST_CA,
    SC_OPEN_WEB_DIR, SC_OPEN_DATA_DIR, SC_OPEN_SERVER_INI, SC_OPEN_IN_EDITOR,
    SC_TAB_SITES, SC_TAB_REQ, SC_TAB_MON, SC_LF_ALL, SC_LF_WEB, SC_LF_PHP, SC_LF_API, SC_LF_MYSQL, SC_LF_MAIL,
    SC_CLEAR_LOG, SC_NEW_SITE, SC_IMPORT, SC_TOOLS, SC_GET_PHP, SC_RECHECK, SC_COUNT
} ServerCmd;
ViewAction   server_panel_command(ServerPanel* p, ServerCmd c);
// voce attiva? *checked: 1 spuntata, 0 no, -1 senza segno di spunta
bool         server_panel_cmd_state(const ServerPanel* p, ServerCmd c, int* checked);

#endif
