#include "../app/i18n.h"
#include "server_view.h"
#include "theme.h"
#include "settings.h"
#include "line_edit.h"
#include "button.h"
#include "sites_view.h"
#include "folder_pick.h"
#include "../app/sites.h"
#include "../app/devtools.h"
#include "../server/server.h"
#include "../server/fastcgi.h"
#include "../server/tls.h"
#include "../platform_compat.h"      // prima di windows.h (come service.c): niente dichiarazioni doppie
#ifndef _WIN32
#include <unistd.h>
#include <limits.h>
#else
#include <windows.h>
#endif
#include "../bridge/db_api.h"
#include "../../include/common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static bool in_rect(Rect r, int x, int y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void text_center(PlatformWindow* win, Rect r, const char* t, Color c, int size, FontStyle st) {
    int tw = platform_measure_text_ex(win, t, -1, size, st);
    platform_draw_text_ex(win, t, -1, (Point){r.x + (r.w - tw) / 2, ui_text_y(win, r, size, st)}, c, size, st);
}

static int text_wrap(PlatformWindow* win, const char* t, int x, int y, int w, Color c, int size) {
    return ui_text_wrap(win, tr(t), x, y, w, c, size);
}

// ═════════════════════════════════════════════════════════════════
//  Schermata iniziale
// ═════════════════════════════════════════════════════════════════

static const char* const START_TITLE[2] = { "SQL editor", "API server" };
static const char* const START_TEXT[2] = {
    "Write and run queries, explore the schema, read execution plans, import and export data.",
    "PHP sites, MySQL databases, mail and the HTTP/JSON API in one program. Live request log.",
};

static void draw_start_icon(PlatformWindow* win, int k, int cx, int cy, Color c, Color bg) {
    if (k == 0) {                                   // editor: righe di codice
        for (int i = 0; i < 4; i++) {
            int w = (i == 1 ? 26 : i == 3 ? 14 : 34);
            platform_fill_rect_rounded(win, (Rect){cx - 17 + (i == 1 || i == 2 ? 6 : 0), cy - 13 + i * 8, w, 4}, c, 2);
        }
    } else {                                        // server: due "rack" con i led
        for (int i = 0; i < 2; i++) {
            Rect r = { cx - 18, cy - 15 + i * 16, 36, 13 };
            ui_round_box(win, r, bg, c, 3);
            ui_circle(win, r.x + 7, r.y + 6, 2, c);
            platform_fill_rect(win, (Rect){r.x + 14, r.y + 5, 16, 2}, c);
        }
    }
}

void start_screen_draw(StartScreen* s, PlatformWindow* win, int w, int h, const char* data_dir) {
    platform_clear(win, TH_BG);
    int cw = SV_MIN(760, w - 48);
    int card_w = (cw - 20) / 2, card_h = 200;
    bool stacked = card_w < 250;                    // finestra stretta: schede una sopra l'altra
    if (stacked) card_w = cw;
    int total_h = 96 + (stacked ? card_h * 2 + 16 : card_h) + 70;
    int x0 = (w - cw) / 2, y = SV_MAX(24, (h - total_h) / 2);

    ui_icon_logo(win, x0 + 18, y + 18, 34);
    platform_draw_text_ex(win, SV_NAME, -1, (Point){x0 + 46, y + 2}, TH_TEXT, 22, FONT_UI_BOLD);
    platform_draw_text_ex(win, tr("How do you want to use SegVault?"), -1, (Point){x0 + 46, y + 34}, TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
    y += 96;

    for (int k = 0; k < 2; k++) {
        Rect r = stacked ? (Rect){x0, y + k * (card_h + 16), card_w, card_h} : (Rect){x0 + k * (card_w + 20), y, card_w, card_h};
        s->cards[k] = r;
        bool hot = s->hover == k || (s->hover < 0 && s->focus == k);
        ui_round_box(win, r, hot ? TH_ELEVATED_HOVER : TH_SURFACE, hot ? TH_ACCENT : TH_BORDER, 10);
        Rect ic = { r.x + 20, r.y + 20, 52, 52 };
        platform_fill_rect_rounded(win, ic, hot ? TH_ACCENT_SOFT : TH_ELEVATED, 10);
        draw_start_icon(win, k, ic.x + 26, ic.y + 26, hot ? TH_ACCENT_TEXT : TH_TEXT_MUTED, hot ? TH_ACCENT_SOFT : TH_ELEVATED);
        platform_draw_text_ex(win, tr(START_TITLE[k]), -1, (Point){r.x + 20, r.y + 88}, TH_TEXT, 17, FONT_UI_BOLD);
        text_wrap(win, START_TEXT[k], r.x + 20, r.y + 116, r.w - 40, TH_TEXT_MUTED, TH_FONT_SMALL + 1);
        char key[8];
        snprintf(key, sizeof(key), "%d", k + 1);
        Rect kr = { r.x + r.w - 34, r.y + 18, 18, 18 };
        ui_round_box(win, kr, TH_ELEVATED, TH_BORDER, 4);
        text_center(win, kr, key, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
    }
    y += stacked ? card_h * 2 + 16 : card_h;
    y += 22;

    Rect cb = { x0, y, 16, 16 };
    s->remember_box = (Rect){x0, y - 4, 340, 24};
    ui_round_box(win, cb, s->remember ? TH_ACCENT : TH_SURFACE, s->remember ? TH_ACCENT : TH_BORDER_STRONG, 4);
    if (s->remember) ui_icon_check(win, cb.x + 8, cb.y + 8, 11, TH_ON_ACCENT);
    platform_draw_text_ex(win, tr("Remember my choice (change it in Settings \xe2\x80\xba Server)"), -1,
                          (Point){x0 + 26, ui_text_y(win, cb, TH_FONT_UI, FONT_UI)}, TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
    ui_text_clipped(win, tr("Keys: 1 / 2, or arrows and Enter"), x0, y + 32, cw, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    char dd[600];
    snprintf(dd, sizeof(dd), tr("Data: %s"), data_dir && data_dir[0] ? data_dir : "./data");
    ui_text_clipped(win, dd, x0, y + 50, cw, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
}

ViewAction start_screen_event(StartScreen* s, const sEvent* evt) {
    switch (evt->type) {
        case EVT_MOUSE_MOVE: {
            s->mx = evt->mouse_x; s->my = evt->mouse_y;
            int h = in_rect(s->cards[0], s->mx, s->my) ? 0 : in_rect(s->cards[1], s->mx, s->my) ? 1 : -1;
            if (h != s->hover) { s->hover = h; return VIEW_REDRAW; }
            return VIEW_NONE;
        }
        case EVT_MOUSE_DOWN:
            if (evt->mouse_button != SV_MOUSE_LEFT) return VIEW_NONE;
            if (in_rect(s->cards[0], evt->mouse_x, evt->mouse_y)) return VIEW_OPEN_EDITOR;
            if (in_rect(s->cards[1], evt->mouse_x, evt->mouse_y)) return VIEW_OPEN_SERVER;
            if (in_rect(s->remember_box, evt->mouse_x, evt->mouse_y)) { s->remember = !s->remember; return VIEW_REDRAW; }
            return VIEW_NONE;
        case EVT_CHAR:
            if (evt->character == '1') return VIEW_OPEN_EDITOR;
            if (evt->character == '2') return VIEW_OPEN_SERVER;
            if (evt->character == ' ') { s->remember = !s->remember; return VIEW_REDRAW; }
            return VIEW_NONE;
        case EVT_KEY_DOWN:
            if (evt->key == KEY_LEFT || evt->key == KEY_UP)    { s->focus = 0; s->hover = -1; return VIEW_REDRAW; }
            if (evt->key == KEY_RIGHT || evt->key == KEY_DOWN || evt->key == KEY_TAB) { s->focus = !s->focus; s->hover = -1; return VIEW_REDRAW; }
            if (evt->key == KEY_ENTER) return s->focus ? VIEW_OPEN_SERVER : VIEW_OPEN_EDITOR;
            if (evt->key == KEY_ESCAPE) return VIEW_OPEN_EDITOR;
            return VIEW_NONE;
        default:
            return VIEW_NONE;
    }
}

// ═════════════════════════════════════════════════════════════════
//  Pannello del server
//  Stessa struttura dell'editor: toolbar, sidebar a sinistra (qui le opzioni del server al posto
//  dell'explorer), intestazione "REQUESTS" come "RESULTS", griglia del registro, barra di stato.
// ═════════════════════════════════════════════════════════════════

#define SP_TOOLBAR_H  52
#define SP_HEADER_H   38          // intestazioni "SERVER" e "REQUESTS" (come EXPLORER / RESULTS)
#define SP_FOOTER_H   26
#define SP_ROW_H      26          // righe del registro
#define SP_SIDEBAR_W  340         // predefinita; il bordo si trascina (side_w)
#define SP_SIDEBAR_MIN 260
#define SP_SIDE_GROUPS 5          // gruppi della sidebar che si aprono e chiudono

enum {
    HIT_COPY_URL, HIT_COPY_LAN, HIT_PORT_MINUS, HIT_PORT_PLUS, HIT_ACCESS_LOCAL, HIT_ACCESS_LAN,
    HIT_TOKEN_OFF, HIT_TOKEN_ON, HIT_COPY_TOKEN, HIT_NEW_TOKEN, HIT_COPY_ROOTPW, HIT_CORS_OFF, HIT_CORS_ON, HIT_TIME_MINUS,
    HIT_TIME_PLUS, HIT_COPY_EXAMPLE, HIT_CLEAR_LOG, HIT_OPEN_SITE, HIT_CLEAR_WEB, HIT_BROWSE_WEB, HIT_USERS_OFF, HIT_USERS_ON, HIT_TAB_REQ, HIT_TAB_MON, HIT_MYSQL_OFF, HIT_MYSQL_ON, HIT_COPY_MYSQL, HIT_PHP_OFF, HIT_PHP_ON, HIT_MAIL_OFF, HIT_MAIL_ON, HIT_OPEN_MAIL, HIT_OPEN_DASH, HIT_HTTPS_OFF, HIT_HTTPS_ON, HIT_TRUST_CA, HIT_OPEN_HTTPS, HIT_EDIT_PHPINI, HIT_LF0, HIT_LF1, HIT_LF2, HIT_LF3, HIT_LF4, HIT_LF5, HIT_AUTO_OFF, HIT_AUTO_ON, HIT_USE_PORT, HIT_STOP_OTHER, HIT_TAB_SITES, HIT_CLEAR_SITE, HIT_MAIL0, HIT_MAIL_LAST = HIT_MAIL0 + 4, HIT_GROUP0, HIT_GROUP_LAST = HIT_GROUP0 + SP_SIDE_GROUPS - 1, HIT_COUNT
};

enum { ACT_NONE, ACT_TOGGLE, ACT_COPY, ACT_ADMIN };

#define MON_SECS 120             // secondi mostrati nei grafici

struct ServerPanel {
    PlatformWindow* win;
    char            data_dir[512];
    char            settings_path[1100];
    SvServer*       srv;
    PlatformThread* thread;
    char            token[65];
    char            root_pw[64];            // P4.21: password di root della cartella dei dati ("" = modalità aperta)
    char            error[700];
    // P4.22: porta occupata -> "Use port N instead": quale impostazione cambiare e, se era un servizio acceso da qui
    // e rimesso a spento, quale riaccendere
    int             fix_port;
    int*            fix_setting;
    int*            fix_enable;
    int             fix_pid;                // P4.22: la porta la tiene un altro SegVault: "Stop the other SegVault"
    char            url[96], lan_url[96], mysql_addr[96];
    SvStats         stats;
    SvLogEntry      log[SV_LOG_MAX];
    int             nlog;
    long long       log_seq;         // ultimo numero di richiesta mostrato
    long long       log_cleared;     // richieste nascoste da "Clear"
    int             log_scroll;
    Rect            log_rect;
    Rect            side_view;       // parte visibile della colonna delle opzioni (scorre con la rotella)
    int             side_scroll;     // pixel scorsi
    int             side_content;    // altezza del contenuto
    int             side_w;          // larghezza scelta trascinando il bordo (0 = predefinita); salvata nella sessione
    int             side_cur;        // larghezza dell'ultimo disegno (dove sta il bordo)
    int             side_max;        // larghezza massima all'ultimo disegno
    unsigned        side_closed;     // gruppi chiusi (bit per gruppo), salvati nella sessione
    bool            side_drag, side_hover;
    uint64_t        last_poll;
    int             last_uptime;
    LineEdit*       port_edit;
    Button*         btn_toggle;      // Start / Stop (F5)
    Button*         btn_copy;        // Copy address
    Button*         btn_admin;       // Admin pages (cruscotto, posta: un link monouso che lascia il cookie di sessione)
    int             pending;         // azione chiesta da un pulsante (ACT_*)
    Rect            hit[HIT_COUNT];
    int             mx, my;
    char            flash[64];       // "Copied" al posto del testo del controllo
    LineEdit*       web_edit;        // cartella del sito servito insieme all'API (come la htdocs di XAMPP)
    char            web_dir[1024];
    int             apps_mysql_port;  // P4.22: porta MySQL scritta nei .env / wp-config.php dei siti (apps_mysql_port=)
    char            php_cgi[1024];   // percorso di php-cgi scelto a mano (server.ini "php_cgi="); "" = cercato
    char            php_desc[600];   // processi PHP del server avviato
    char            site_url[96];
    char            mail_url[128], dash_url[128], https_url[128];
    char            trust_msg[400];  // esito di "Trust certificate"
    int             log_filter;      // registro: 0 tutto, 1 web, 2 PHP, 3 API, 4 MySQL, 5 posta
    int             mail_count;
    SvMailItem      mail_last[5];   // P4.14: gli ultimi messaggi, dal più recente (righe cliccabili)
    int             n_mail_last;
    // siti con nome da server.ini ("site.blog=/percorso" o "site.app=http://127.0.0.1:5173")
    // (senza tetto, P3.11: con 32 il pannello ne leggeva 32 e riscrivendo il file cancellava gli altri)
    SvSite*         sites;           // name / target malloc'd (sites_free)
    int             n_sites;
    int             flash_hit;
    uint64_t        flash_until;
    // pagina Monitor
    int             tab;             // 0 = registro delle richieste, 1 = Monitor, 2 = siti (la prima, predefinita)
    SitesView*      sites_view;      // scheda dei siti (sites_view.c)
    Rect            sites_area;
    char            site_filter[64]; // registro: solo le richieste di questo sito ("" = tutte)
    char            share_site[64];  // U6: il sito sul tunnel pubblico ("" = nessuno)
    char            php_names[8][24];// versioni di PHP trovate (per la scheda dei siti)
    int             n_php_names;
    bool            have_composer;   // composer nel PATH (modello Laravel della procedura)
    bool            have_npm;        // npm nel PATH (Next.js e SvelteKit)
    bool            have_php;        // un php-cgi c'è (altrimenti la vista Siti lo dice e offre di prenderlo)
    bool            have_editor;     // VS Code nel PATH: voce "Apri in VS Code" nelle schede
    uint64_t        last_sites;      // ultima lettura dei siti (nuove cartelle create fuori dall'app)
    SvBucket        series[MON_SECS];
    DbEngineStats   es;
    bool            have_es;
    uint64_t        last_mon;
    Rect            chart_req, chart_lat;   // aree dei grafici (per il tooltip)
    int             top;             // altezza della barra dei menu della finestra sopra il pannello
};

static void on_toggle(void* ud) { ((ServerPanel*)ud)->pending = ACT_TOGGLE; }
static void on_copy(void* ud)   { ((ServerPanel*)ud)->pending = ACT_COPY; }
static void on_admin(void* ud)  { ((ServerPanel*)ud)->pending = ACT_ADMIN; }

static bool token_required(void);
static bool token_load(ServerPanel* p, bool regenerate);
static void web_load(ServerPanel* p);
static void web_commit(ServerPanel* p);

ServerPanel* server_panel_create(PlatformWindow* win) {
    ServerPanel* p = calloc(1, sizeof(ServerPanel));
    if (!p) return NULL;
    p->win = win;
    p->port_edit = line_edit_create("8484");
    if (p->port_edit) p->port_edit->win = win;
    p->web_edit = line_edit_create("Folder with index.html (optional)");
    if (p->web_edit) p->web_edit->win = win;
    p->btn_toggle = button_create(0, 0, 0, 0, "Start server", on_toggle, p);
    p->btn_copy   = button_create(0, 0, 0, 0, "Copy address", on_copy, p);
    p->btn_admin  = button_create(0, 0, 0, 0, "Admin pages", on_admin, p);
    if (p->btn_toggle) button_set_hint(p->btn_toggle, "F5");
    p->flash_hit = -1;
    p->sites_view = sites_view_create(win);
    p->tab = 2;
    return p;
}

static void web_path(ServerPanel* p, char* out, size_t n);
static void web_save(ServerPanel* p);
static void save_settings(ServerPanel* p);

// la scheda dei siti rilegge cartelle e server.ini con l'ambiente del pannello
static void sites_reload(ServerPanel* p) {
    if (!p->sites_view) return;
    char ini[600], def[1100];
    web_path(p, ini, sizeof(ini));
    const char* home = getenv("HOME");
#ifdef _WIN32
    if (!home) home = getenv("USERPROFILE");
#endif
    snprintf(def, sizeof(def), "%s/SegVault/www", home && home[0] ? home : ".");
    const char* names[8];
    for (int i = 0; i < p->n_php_names; i++) names[i] = p->php_names[i];
    SitesEnv env = { p->web_dir, def, ini, g_settings.server_port, g_settings.server_https ? g_settings.server_https_port : 0,
                     g_settings.server_mysql_port, g_settings.server_php != 0, g_settings.server_mysql != 0, p->have_composer,
                     names, p->n_php_names, p->php_cgi, p->have_php, p->have_editor, p->have_npm };
    sites_view_reload(p->sites_view, &env);
}

static void php_names_load(ServerPanel* p) {
    FcgiPhpVersion found[8];
    p->n_php_names = fcgi_find_php_versions(found, 8);
    for (int i = 0; i < p->n_php_names; i++) snprintf(p->php_names[i], sizeof(p->php_names[0]), "%.23s", found[i].version);
    p->have_composer = sites_composer_available();
    p->have_npm = sites_npm_available();
    char tmp[1024];
    p->have_php = p->php_cgi[0] || p->n_php_names > 0 || fcgi_find_php_cgi(tmp, sizeof(tmp));
    p->have_editor = devtools_editor_available();
}

SitesView* server_panel_sites(ServerPanel* p) { return p ? p->sites_view : NULL; }

// U6: tunnel pubblico verso il sito nm ("" = chiuderlo); avvia il server se è fermo
static void share_open(ServerPanel* p, const char* nm) {
    char m[900], err[600];
    if (nm[0] && !p->srv && !server_panel_start(p)) {
        snprintf(m, sizeof(m), tr("The server did not start: %.700s"), p->error[0] ? p->error : tr("see the left column"));
        sites_view_status(p->sites_view, m, true);
        return;
    }
    if (p->srv && !sv_server_share(p->srv, nm, err, sizeof(err))) {
        sites_view_status(p->sites_view, err, true);
        return;
    }
    snprintf(p->share_site, sizeof(p->share_site), "%.63s", p->srv ? nm : "");
    sites_view_share(p->sites_view, p->share_site, "");
    sites_view_status(p->sites_view, tr(p->share_site[0] ? "Opening the tunnel: the public address appears on the card" : "Sharing stopped"), false);
}

// dopo sites_view_apply (creazione, versione di PHP, rimozione): cartella web, PHP e MySQL da accendere, server.ini
// riletto, server riavviato se serve, siti riletti
void server_panel_after_sites(ServerPanel* p) {
    if (!p || !p->sites_view) return;
    SitesApplied ap;
    sites_view_applied(p->sites_view, &ap);
    bool changed = false;
    if (ap.web_dir[0]) {
        snprintf(p->web_dir, sizeof(p->web_dir), "%s", ap.web_dir);
        if (p->web_edit) line_edit_set_text(p->web_edit, p->web_dir);
        web_save(p);
        changed = true;
    }
    if (ap.php_on && !g_settings.server_php) { g_settings.server_php = 1; changed = true; }
    if (ap.mysql_on && !g_settings.server_mysql) { g_settings.server_mysql = 1; changed = true; }
    web_load(p);
    if (changed) save_settings(p);
    if ((changed || ap.restart) && p->srv) { server_panel_stop(p); server_panel_start(p); }
    if (ap.rescan) php_names_load(p);                    // PHP appena scaricato: versioni e avviso da rileggere
    sites_reload(p);
}

void server_panel_set_paths(ServerPanel* p, const char* data_dir, const char* settings_path) {
    if (!p) return;
    snprintf(p->data_dir, sizeof(p->data_dir), "%s", data_dir ? data_dir : "");
    snprintf(p->settings_path, sizeof(p->settings_path), "%s", settings_path ? settings_path : "");
    if (token_required()) token_load(p, false);
    if (!sv_root_password(p->data_dir[0] ? p->data_dir : ".", false, p->root_pw, sizeof(p->root_pw), NULL)) p->root_pw[0] = '\0';
    web_load(p);
    if (p->web_edit) line_edit_set_text(p->web_edit, p->web_dir);
    php_names_load(p);
    sites_reload(p);
}

bool server_panel_running(const ServerPanel* p) { return p && p->srv; }

// un link monouso che apre il cruscotto (le pagine di amministrazione vogliono il cookie di sessione che lascia)
const char* server_panel_dashboard_url(const ServerPanel* p) {
    static char link[400];
    if (!p || !p->srv) return "";
    return sv_server_admin_link(p->srv, NULL, link, sizeof(link)) ? link : p->dash_url;
}

static bool token_required(void) { return g_settings.server_token || g_settings.server_lan || g_settings.server_cors; }

static void token_path(ServerPanel* p, char* out, size_t n) {
    snprintf(out, n, "%s%s%s", p->data_dir, p->data_dir[0] ? "/" : "", "server.token");
}

// token salvato nella cartella dati (resta uguale fra un avvio e l'altro); creato se manca
static bool token_load(ServerPanel* p, bool regenerate) {
    char path[600];
    token_path(p, path, sizeof(path));
    if (!regenerate) {
        FILE* f = fopen(path, "rb" SV_FE);
        if (f) {
            size_t n = fread(p->token, 1, sizeof(p->token) - 1, f);
            fclose(f);
            p->token[n] = '\0';
            p->token[strcspn(p->token, "\r\n ")] = '\0';
            if (strlen(p->token) >= 16) return true;
        }
    }
    if (!sv_random_token(p->token, 24)) { p->token[0] = '\0'; return false; }
    // il token apre l'API: solo il proprietario lo legge (0600 / ACL protetta), scritto per intero o niente
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = sv_fopen_private(tmp, "wb");
    if (f) { fprintf(f, "%s\n", p->token); sv_fclose_replace(f, tmp, path); }
    return true;
}

// cartella web e PHP in <data>/server.ini ("web_folder=...", "php_cgi=...")
static void web_path(ServerPanel* p, char* out, size_t n) {
    snprintf(out, n, "%s%s%s", p->data_dir, p->data_dir[0] ? "/" : "", "server.ini");
}

static void panel_sites_free(ServerPanel* p) {
    for (int i = 0; i < p->n_sites; i++) {
        free((char*)p->sites[i].name); free((char*)p->sites[i].target); free((char*)p->sites[i].php); free((char*)p->sites[i].proc);
    }
    free(p->sites);
    p->sites = NULL;
    p->n_sites = 0;
}

#define WEB_INI_MAX (1 << 20)        // server.ini è una manciata di righe: oltre 1 MB non lo si tocca

// tutto server.ini in memoria (terminato da '\0'); NULL se manca. *too_big: c'è ma non lo si legge
static char* web_read(const char* path, bool* too_big) {
    *too_big = false;
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    char* buf = malloc(WEB_INI_MAX + 1);
    size_t n = buf ? fread(buf, 1, WEB_INI_MAX + 1, f) : 0;
    bool err = !buf || ferror(f) || n > WEB_INI_MAX;
    fclose(f);
    if (err) { free(buf); *too_big = true; return NULL; }
    buf[n] = '\0';
    return buf;
}

static void web_load(ServerPanel* p) {
    char path[600];
    p->web_dir[0] = '\0';
    p->php_cgi[0] = '\0';
    p->apps_mysql_port = 0;
    panel_sites_free(p);
    web_path(p, path, sizeof(path));
    bool too_big;
    char* buf = web_read(path, &too_big);
    if (!buf) return;
    int cap = 0;
    size_t buf_len = strlen(buf);                         // (prima che le righe vengano spezzate)
    for (char* line = buf; line && *line; ) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        size_t l = strlen(line);
        if (l && line[l - 1] == '\r') line[--l] = '\0';
        if (!strncmp(line, "web_folder=", 11)) snprintf(p->web_dir, sizeof(p->web_dir), "%s", line + 11);
        if (!strncmp(line, "php_cgi=", 8)) snprintf(p->php_cgi, sizeof(p->php_cgi), "%s", line + 8);
        if (!strncmp(line, "apps_mysql_port=", 16)) p->apps_mysql_port = atoi(line + 16);
        char* eq = strchr(line, '=');
        if (!strncmp(line, "site.", 5) && eq && eq - line > 5) {
            if (p->n_sites == cap) {
                int nc = cap ? cap * 2 : 16;
                SvSite* g = realloc(p->sites, sizeof(SvSite) * (size_t)nc);
                if (!g) break;
                p->sites = g; cap = nc;
            }
            char* name = malloc((size_t)(eq - line - 5) + 1);
            char* target = strdup(eq + 1);
            if (!name || !target) { free(name); free(target); break; }
            memcpy(name, line + 5, (size_t)(eq - line - 5));
            name[eq - line - 5] = '\0';
            p->sites[p->n_sites].name = name;
            p->sites[p->n_sites].target = target;
            p->sites[p->n_sites].php = NULL;
            p->sites[p->n_sites].proc = NULL;
            p->n_sites++;             // nome e indirizzo li controlla il server (errore visibile all'avvio)
        }
        line = nl ? nl + 1 : NULL;
    }
    // P4.7: site_php.NOME=8.3, versione di PHP di un sito (dopo i siti: l'ordine delle righe non conta). Non
    // "site.NOME.php", che sarebbe un sito chiamato NOME.php. La versione la controlla il server
    for (char* line = buf; line < buf + buf_len; line += strlen(line) + 1) {   // site_proc.NOME=comando (dev server)
        char* eq = strchr(line, '=');
        if (strncmp(line, "site_proc.", 10) || !eq || eq - line <= 10 || !eq[1]) continue;
        size_t nl = (size_t)(eq - line - 10);
        for (int i = 0; i < p->n_sites; i++)
            if (nl == strlen(p->sites[i].name) && !strncasecmp(p->sites[i].name, line + 10, nl)) {
                free((char*)p->sites[i].proc);
                p->sites[i].proc = strdup(eq + 1);
            }
    }
    for (char* line = buf; line < buf + buf_len; line += strlen(line) + 1) {
        char* eq = strchr(line, '=');
        if (strncmp(line, "site_php.", 9) || !eq || eq - line <= 9 || !eq[1]) continue;
        size_t nl = (size_t)(eq - line - 9);
        for (int i = 0; i < p->n_sites; i++)
            if (nl == strlen(p->sites[i].name) && !strncasecmp(p->sites[i].name, line + 9, nl)) {
                free((char*)p->sites[i].php);
                p->sites[i].php = strdup(eq + 1);
            }
    }
    free(buf);
}

// riscrive solo le chiavi del pannello (web_folder, php_cgi): le altre righe (siti, commenti, chiavi che il
// pannello non conosce) restano come sono. Atomico: tmp + fsync + rename
static void web_save(ServerPanel* p) {
    char path[600], tmp[620];
    web_path(p, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    bool too_big;
    char* old = web_read(path, &too_big);
    if (too_big) return;                                  // non si riscrive un file che non si è letto
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) { free(old); return; }
    fprintf(f, "web_folder=%s\n", p->web_dir);
    if (p->php_cgi[0]) fprintf(f, "php_cgi=%s\n", p->php_cgi);
    if (p->apps_mysql_port > 0) fprintf(f, "apps_mysql_port=%d\n", p->apps_mysql_port);
    for (char* line = old; line && *line; ) {
        char* nl = strchr(line, '\n');
        size_t l = nl ? (size_t)(nl - line) : strlen(line);
        if (strncmp(line, "web_folder=", 11) && strncmp(line, "php_cgi=", 8) && strncmp(line, "apps_mysql_port=", 16)) fprintf(f, "%.*s\n", (int)l, line);
        line = nl ? nl + 1 : NULL;
    }
    free(old);
    sv_fclose_replace(f, tmp, path);
}

static void save_settings(ServerPanel* p) {
    if (p->settings_path[0]) settings_save(p->settings_path);
}

static void run_server_thread(void* arg) { sv_server_run((SvServer*)arg); }

// indirizzi dei servizi accesi (dopo l'avvio e dopo ogni interruttore)
static void panel_addrs(ServerPanel* p) {
    if (!p->srv) return;
    snprintf(p->php_desc, sizeof(p->php_desc), "%s", sv_server_php(p->srv));
    // pagine di amministrazione: la loro origine (SV_ADMIN_HOST); aprirle passa da un link monouso (admin_open)
    snprintf(p->mail_url, sizeof(p->mail_url), "http://%s:%d/.segvault/mail/", SV_ADMIN_HOST, sv_server_port(p->srv));
    snprintf(p->dash_url, sizeof(p->dash_url), "http://%s:%d/.segvault/", SV_ADMIN_HOST, sv_server_port(p->srv));
    p->mail_count = sv_server_mail_count(p->srv);
    p->https_url[0] = '\0';
    if (sv_server_https_port(p->srv)) snprintf(p->https_url, sizeof(p->https_url), "https://localhost:%d/", sv_server_https_port(p->srv));
    p->mysql_addr[0] = '\0';
    if (sv_server_mysql_port(p->srv)) snprintf(p->mysql_addr, sizeof(p->mysql_addr), "mysql://127.0.0.1:%d", sv_server_mysql_port(p->srv));
}

// P4.22: la porta MySQL è cambiata dall'ultimo avvio (impostazioni o "Use port N instead"): i .env e wp-config.php
// dei siti che puntavano alla vecchia passano alla nuova, e il pannello lo dice
static void apps_follow_mysql_port(ServerPanel* p, const char* web) {
    int now = sv_server_mysql_port(p->srv);
    if (!now || now == p->apps_mysql_port) return;
    char ini[600];
    web_path(p, ini, sizeof(ini));
    int old = p->apps_mysql_port;
    int n = old > 0 ? sites_update_mysql_port(web, ini, old, now) : 0;
    p->apps_mysql_port = now;
    web_save(p);
    if (n > 0 && p->sites_view) {
        char msg[160];
        snprintf(msg, sizeof(msg), tr("MySQL moved from port %d to %d: %d site config file%s updated"), old, now, n, n == 1 ? "" : "s");
        sites_view_status(p->sites_view, msg, false);
    }
}

// P4.22: errore di porta occupata di una delle porte delle impostazioni: si prepara la prima libera dopo quella
static void port_fix_prepare(ServerPanel* p, const char* err, int* enable) {
    p->fix_port = 0;
    p->fix_setting = NULL;
    p->fix_enable = NULL;
    p->fix_pid = 0;
    int busy = sv_busy_port(err);
    if (!busy) return;
    int* set = busy == g_settings.server_port ? &g_settings.server_port
             : busy == g_settings.server_mysql_port ? &g_settings.server_mysql_port
             : busy == g_settings.server_mail_port ? &g_settings.server_mail_port
             : busy == g_settings.server_https_port ? &g_settings.server_https_port : NULL;
    if (!set) return;
    int np = sv_next_free_port(g_settings.server_lan ? "0.0.0.0" : "127.0.0.1", busy);
    if (!np) return;
    p->fix_port = np;
    p->fix_setting = set;
    p->fix_enable = enable;
    p->fix_pid = sv_busy_segvault_pid(err);
}

// un servizio acceso o spento: con il server in funzione cambia solo lui (gli altri non si fermano)
static void service_switch(ServerPanel* p, int* setting, bool on, SvService svc) {
    if (*setting == (int)on) return;
    *setting = on;
    save_settings(p);
    if (!p->srv) return;
    char e[400];
    p->error[0] = '\0';
    if (!sv_server_service(p->srv, svc, on, e, sizeof(e))) {
        if (strstr(e, "no php-cgi configured")) {
            if (!p->web_dir[0] && p->n_sites == 0) {     // nessuna cartella web: niente da eseguire, il server resta com'è
                snprintf(p->error, sizeof(p->error), "%s", tr("PHP runs the files of the web folder: choose a web folder below, then turn PHP on"));
                *setting = 0;
                save_settings(p);
                return;
            }
            server_panel_stop(p);                        // PHP non era pronto all'avvio (cartella web scelta dopo): riavvio;
            server_panel_start(p);                       // senza php-cgi il server riparte senza PHP e lo dice
            return;
        }
        snprintf(p->error, sizeof(p->error), "%s%s", e, strstr(e, "is in use") ? tr(". Stop that program or change the port in Settings > Server") : "");
        *setting = !on;
        save_settings(p);
        port_fix_prepare(p, e, on ? setting : NULL);
    }
    panel_addrs(p);
}

bool server_panel_start(ServerPanel* p) {
    if (!p) return false;
    if (p->srv) return true;
    p->error[0] = '\0';
    p->fix_port = 0;
    if (token_required() && !p->token[0] && !token_load(p, false)) {
        snprintf(p->error, sizeof(p->error), "%s", tr("Cannot generate a token"));
        return false;
    }
    // cartella del sito: "~" = home; deve esistere
    char web[1100] = "";
    if (p->web_dir[0]) {
        const char* home = getenv("HOME");
        if (!home) home = getenv("USERPROFILE");
        if (p->web_dir[0] == '~' && home) snprintf(web, sizeof(web), "%s%s", home, p->web_dir + 1);
        else snprintf(web, sizeof(web), "%s", p->web_dir);
        struct stat st;
        if (stat(web, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
            snprintf(p->error, sizeof(p->error), tr("Web folder not found: %.200s"), web);
            return false;
        }
    }
    // PHP: il php-cgi di server.ini, altrimenti cercato (php/ accanto a SegVault, PATH, C:\xampp\php, ...)
    // trovato anche con PHP spento: si potrà accendere con il server in funzione
    char php[1024] = "";
    if (p->php_cgi[0]) snprintf(php, sizeof(php), "%s", p->php_cgi);
    else if (!fcgi_find_php_cgi(php, sizeof(php))) php[0] = '\0';
    if (!web[0] && p->n_sites == 0) php[0] = '\0';
    // PHP acceso ma non utilizzabile: il server parte lo stesso senza PHP (prima non partiva affatto, e accendere PHP
    // dal pannello spegneva web, MySQL, posta e HTTPS), l'interruttore torna su Off e il motivo resta in vista
    char php_note[400] = "";
    if (g_settings.server_php && ((!web[0] && p->n_sites == 0) || !php[0])) {
        if (!web[0] && p->n_sites == 0)
            snprintf(php_note, sizeof(php_note), "%s", tr("PHP is off: it runs the files of the web folder. Choose a web folder below, then turn PHP on"));
        else
            snprintf(php_note, sizeof(php_note), "PHP is off: php-cgi not found. Put PHP in a php folder next to SegVault, install it "
                     "(e.g. XAMPP, or php-cgi on Linux), or write php_cgi=PATH in server.ini");
        g_settings.server_php = 0;
        save_settings(p);
    }
    // P4.7: le altre versioni di PHP installate (php/8.3/ accanto a SegVault, php-cgi8.3 sul PATH): un sito usa quella
    // del suo file .php-version
    static FcgiPhpVersion found[8];
    static SvPhpVersion vers[8];
    int nv = php[0] ? fcgi_find_php_versions(found, 8) : 0;
    for (int i = 0; i < nv; i++) { vers[i].version = found[i].version; vers[i].php_cgi = found[i].path; }
    char mail_dir[600], cert_dir[600], admin_key[600];
    snprintf(admin_key, sizeof(admin_key), "%s%sadmin-key", p->data_dir, p->data_dir[0] ? "/" : "");
    snprintf(cert_dir, sizeof(cert_dir), "%s%scerts", p->data_dir, p->data_dir[0] ? "/" : "");
    snprintf(mail_dir, sizeof(mail_dir), "%s%smail", p->data_dir, p->data_dir[0] ? "/" : "");
    SvServerConfig cfg = {
        .sites       = p->sites,
        .n_sites     = p->n_sites,
        .dir_listing = true,
        .cgi         = g_settings.server_cgi != 0,
        .mail        = g_settings.server_mail != 0,
        .mail_port   = g_settings.server_mail_port,
        .mail_dir    = mail_dir,
        .admin_key_file = admin_key,
        .https       = g_settings.server_https != 0,
        .https_port  = g_settings.server_https_port,
        .cert_dir    = cert_dir,
        .http2       = true,
        .php_cgi     = php[0] ? php : NULL,
        .php_versions = vers,
        .n_php_versions = nv,
        .php_start_off = !g_settings.server_php,
        .static_dir  = web[0] ? web : NULL,
        .bind_addr   = g_settings.server_lan ? "0.0.0.0" : "127.0.0.1",
        .port        = g_settings.server_port,
        .token       = token_required() ? p->token : NULL,
        .root_password = !token_required() && p->root_pw[0] ? p->root_pw : NULL,
        .cors_origin = g_settings.server_cors ? "*" : NULL,
        .timeout_ms  = g_settings.server_timeout * 1000,
        .quiet       = true,
        .require_login = g_settings.server_users != 0,
        .mysql       = g_settings.server_mysql != 0,
        .mysql_port  = g_settings.server_mysql_port,
        .max_mysql   = g_settings.server_max_mysql,
    };
    char err[600];
    p->srv = sv_server_start(&cfg, err, sizeof(err));
    // porte occupate: chi le usa, e come uscirne (fermare l'altro programma o cambiare porta)
    if (!p->srv && strstr(err, "is in use"))
        snprintf(err + strlen(err), sizeof(err) - strlen(err), tr(". Stop that program, turn the service off, or change its port in Settings > Server"));
    if (!p->srv) { snprintf(p->error, sizeof(p->error), "%s", err); port_fix_prepare(p, err, NULL); return false; }
    panel_addrs(p);
    p->thread = platform_thread_start(run_server_thread, p->srv);
    if (!p->thread) {
        sv_server_free(p->srv);
        p->srv = NULL;
        snprintf(p->error, sizeof(p->error), "%s", tr("Cannot start the server thread"));
        return false;
    }
    snprintf(p->url, sizeof(p->url), "http://127.0.0.1:%d%s", sv_server_port(p->srv), sv_server_api_prefix(p->srv));
    apps_follow_mysql_port(p, web);
    snprintf(p->site_url, sizeof(p->site_url), "http://127.0.0.1:%d/", sv_server_port(p->srv));
    panel_addrs(p);
    char ip[64];
    p->lan_url[0] = '\0';
    if (g_settings.server_lan && sv_local_ip(ip, sizeof(ip)))
        snprintf(p->lan_url, sizeof(p->lan_url), "http://%s:%d%s", ip, sv_server_port(p->srv), sv_server_api_prefix(p->srv));
    p->log_seq = -1;            // aggiorna subito statistiche e registro
    p->nlog = 0;
    p->log_cleared = 0;
    p->last_poll = 0;
    if (php_note[0]) snprintf(p->error, sizeof(p->error), "%s", php_note);   // (il server è partito, PHP no: perché)
    return true;
}

void server_panel_stop(ServerPanel* p) {
    if (!p || !p->srv) return;
    sv_server_stop(p->srv);
    if (p->thread) platform_thread_join(p->thread);   // il ciclo di accettazione esce entro 200 ms
    p->thread = NULL;
    sv_server_free(p->srv);                           // chiude le connessioni e attende i loro thread
    p->srv = NULL;
    p->stats.connections = 0;
    p->stats.busy = false;
    p->share_site[0] = '\0';                          // il tunnel muore col server; riaprirlo darebbe un altro indirizzo
    sites_view_share(p->sites_view, "", "");
}

void server_panel_destroy(ServerPanel* p) {
    if (!p) return;
    server_panel_stop(p);
    if (p->port_edit) widget_destroy((Widget*)p->port_edit);
    if (p->btn_toggle) widget_destroy((Widget*)p->btn_toggle);
    if (p->btn_copy) widget_destroy((Widget*)p->btn_copy);
    if (p->btn_admin) widget_destroy((Widget*)p->btn_admin);
    if (p->web_edit) widget_destroy((Widget*)p->web_edit);
    sites_view_destroy(p->sites_view);
    panel_sites_free(p);
    free(p);
}

// una modifica alle opzioni: salvata e applicata riavviando il server
static void config_changed(ServerPanel* p) {
    save_settings(p);
    if (token_required() && !p->token[0]) token_load(p, false);
    if (p->srv) { server_panel_stop(p); server_panel_start(p); }
}

bool server_panel_tick(ServerPanel* p, uint64_t now_ms) {
    if (!p) return false;
    bool redraw = false;
    if (p->port_edit && line_edit_tick(p->port_edit, now_ms)) redraw = true;
    if (p->web_edit && line_edit_tick(p->web_edit, now_ms)) redraw = true;
    int fp = folder_pick_poll(p->web_edit);
    if (fp > 0) { web_commit(p); redraw = true; }
    else if (fp < 0) {
        snprintf(p->error, sizeof(p->error), "%s", tr("No folder dialog on this system (install zenity or kdialog): type the path"));
        redraw = true;
    }
    if (p->flash_hit >= 0 && now_ms >= p->flash_until) { p->flash_hit = -1; redraw = true; }
    if (p->tab == 2 && p->sites_view) {
        if (sites_view_tick(p->sites_view, now_ms)) redraw = true;
        char cf_site[64];
        if (sites_view_take_share(p->sites_view, cf_site, sizeof(cf_site))) { share_open(p, cf_site); redraw = true; }
        if (p->srv && p->share_site[0]) {                // U6: l'indirizzo arriva da cloudflared dopo qualche secondo
            char u[200];
            sv_server_share_url(p->srv, u, sizeof(u));
            if (u[0] == '!') {                           // il tunnel non si collega: si chiude e si dice perché
                share_open(p, "");
                sites_view_status(p->sites_view, tr(u + 1), true);
                redraw = true;
            } else if (sites_view_share(p->sites_view, p->share_site, u)) {
                redraw = true;
                if (u[0]) {                              // pronto da incollare: niente clic sulla scheda
                    char m[300];
                    platform_set_clipboard(p->win, u);
                    snprintf(m, sizeof(m), tr("Public address copied: %.200s"), u);
                    sites_view_status(p->sites_view, m, false);
                }
            }
        }
        if (now_ms - p->last_sites >= 3000 && !sites_view_modal(p->sites_view)) {   // cartelle nuove fatte fuori dall'app
            p->last_sites = now_ms;
            sites_reload(p);
            redraw = true;
        }
    }
    if (p->tab == 1 && now_ms - p->last_mon >= 1000) {      // Monitor: dati una volta al secondo
        p->last_mon = now_ms;
        if (p->srv) sv_server_series(p->srv, p->series, MON_SECS);
        p->have_es = db_engine_stats(&p->es);
        redraw = true;
    }
    if (!p->srv || now_ms - p->last_poll < 250) return redraw;
    p->last_poll = now_ms;
    SvStats st;
    sv_server_stats(p->srv, &st);
    if (st.requests != p->log_seq) {
        p->nlog = sv_server_recent(p->srv, p->log, SV_LOG_MAX);
        p->log_seq = st.requests;
        redraw = true;
    }
    int mc = sv_server_mail_count(p->srv);
    long top = p->n_mail_last ? p->mail_last[0].id : 0;
    p->n_mail_last = sv_server_mail_recent(p->srv, p->mail_last, 5);
    if (mc != p->mail_count || top != (p->n_mail_last ? p->mail_last[0].id : 0)) { p->mail_count = mc; redraw = true; }
    if ((int)st.uptime_s != p->last_uptime || st.connections != p->stats.connections || st.busy != p->stats.busy) redraw = true;
    p->last_uptime = (int)st.uptime_s;
    p->stats = st;
    return redraw;
}

// ── disegno ─────────────────────────────────────────────────────

// testo cliccabile piccolo (Copy, New, Clear): come i pulsanti "ghost" dell'editor
static void link_btn(ServerPanel* p, int id, Rect r, const char* label, bool enabled) {
    PlatformWindow* win = p->win;
    p->hit[id] = enabled ? r : (Rect){0, 0, 0, 0};
    bool hov = enabled && in_rect(r, p->mx, p->my);
    if (hov) platform_fill_rect_rounded(win, r, TH_HOVER, 5);
    const char* l = p->flash_hit == id ? p->flash : tr(label);
    Color c = !enabled ? TH_TEXT_FAINT : p->flash_hit == id ? TH_SUCCESS : hov ? TH_TEXT : TH_TEXT_MUTED;
    text_center(win, r, l, c, TH_FONT_SMALL + 1, FONT_UI);
}

static int link_w(ServerPanel* p, const char* label) {
    return platform_measure_text_ex(p->win, tr(label), -1, TH_FONT_SMALL + 1, FONT_UI) + 16;
}

// controllo a due posizioni (stesso stile delle schede dei risultati)
static void segmented(ServerPanel* p, int id0, Rect r, const char* a, const char* b, int sel, bool enabled) {
    PlatformWindow* win = p->win;
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER, 6);
    for (int k = 0; k < 2; k++) {
        Rect h = { r.x + 2 + k * (r.w - 4) / 2, r.y + 2, (r.w - 4) / 2, r.h - 4 };
        p->hit[id0 + k] = enabled ? h : (Rect){0, 0, 0, 0};
        bool on = sel == k, hov = enabled && !on && in_rect(h, p->mx, p->my);
        if (on) platform_fill_rect_rounded(win, h, enabled ? TH_ACCENT_SOFT : TH_ELEVATED, 5);
        else if (hov) platform_fill_rect_rounded(win, h, TH_HOVER, 5);
        // bloccato (es. token obbligatorio in rete): la scelta attiva resta leggibile
        Color tc = on ? (enabled ? TH_ACCENT_TEXT : TH_TEXT_MUTED) : (enabled ? TH_TEXT_MUTED : TH_TEXT_FAINT);
        text_center(win, h, tr(k ? b : a), tc, TH_FONT_SMALL + 1, on ? FONT_UI_BOLD : FONT_UI);
    }
}

// [−] valore [+]
static bool rect_inside(Rect a, Rect b) {
    return a.y >= b.y && a.y + a.h <= b.y + b.h;
}

// campo vero (LineEdit) nella sidebar: si disegna solo se sta tutto nella parte visibile, perché il suo clip
// sostituisce quello della sidebar; a metà sotto l'intestazione resta la sua cornice con il testo
static void side_field(ServerPanel* p, Widget* f, Rect v, const char* text) {
    PlatformWindow* win = p->win;
    f->bounds = v;
    f->visible = rect_inside(v, p->side_view);
    if (f->visible) { widget_draw(f, win); platform_set_clip(win, p->side_view); return; }
    ui_round_box(win, v, TH_EDITOR_BG, TH_BORDER, 6);
    platform_draw_text_ex(win, text, -1, (Point){v.x + 8, ui_text_y(win, v, TH_FONT_SMALL + 1, FONT_MONO)}, TH_TEXT,
                          TH_FONT_SMALL + 1, FONT_MONO);
}

static void stepper(ServerPanel* p, int id_minus, int id_plus, Rect r, const char* value, Widget* field) {
    PlatformWindow* win = p->win;
    Rect m = { r.x, r.y, r.h, r.h }, pl = { r.x + r.w - r.h, r.y, r.h, r.h };
    for (int k = 0; k < 2; k++) {
        Rect b = k ? pl : m;
        int id = k ? id_plus : id_minus;
        p->hit[id] = b;
        bool hov = in_rect(b, p->mx, p->my);
        ui_round_box(win, b, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, hov ? TH_BORDER_STRONG : TH_BORDER, 6);
        text_center(win, b, k ? "+" : "\xe2\x88\x92", TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
    }
    Rect v = { m.x + m.w + 4, r.y, r.w - 2 * r.h - 8, r.h };
    if (field) side_field(p, field, v, value);
    else {
        ui_round_box(win, v, TH_EDITOR_BG, TH_BORDER, 6);
        text_center(win, v, value, TH_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
    }
}

// etichetta di sezione della sidebar (come "EXPLORER")
static int section_label(PlatformWindow* win, const char* t, int x, int y) {
    platform_draw_text_ex(win, tr(t), -1, (Point){x, y}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    return y + platform_text_height(win, TH_FONT_SMALL, FONT_UI_BOLD) + 6;
}

// gruppo della sidebar che si apre e chiude con un clic (come le cartelle dell'explorer); true se aperto
static bool side_group(ServerPanel* p, int g, const char* t, int SW, int* y) {
    PlatformWindow* win = p->win;
    Rect r = { 6, *y, SW - 13, 28 };
    bool open = !(p->side_closed & (1u << g));
    p->hit[HIT_GROUP0 + g] = r;
    if (in_rect(r, p->mx, p->my) && in_rect(p->side_view, p->mx, p->my)) platform_fill_rect_rounded(win, r, TH_HOVER, 5);
    ui_icon_chevron(win, 18, r.y + r.h / 2, 12, open ? CHEVRON_DOWN : CHEVRON_RIGHT, TH_TEXT_MUTED);
    platform_draw_text_ex(win, tr(t), -1, (Point){30, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI_BOLD)}, TH_TEXT,
                          TH_FONT_SMALL + 1, FONT_UI_BOLD);
    *y += r.h + (open ? 6 : 4);
    return open;
}

// linea del ramo aperto, sotto la freccia del gruppo
static void group_guide(PlatformWindow* win, int y0, int y1) {
    if (y1 - y0 > 16) platform_fill_rect(win, (Rect){18, y0 - 2, 1, y1 - y0 - 12}, TH_BORDER);
}

static int sidebar_width(ServerPanel* p, int W) {
    int def = W >= 900 ? SP_SIDEBAR_W : SV_MAX(SP_SIDEBAR_MIN, W * 34 / 100);
    int max = SV_MAX(SP_SIDEBAR_MIN, W - 360);              // il registro resta leggibile
    return SV_CLAMP(p->side_w > 0 ? p->side_w : def, SP_SIDEBAR_MIN, max);
}

void server_panel_get_layout(ServerPanel* p, int* side_w, int* closed) {
    *side_w = p ? p->side_w : 0;
    *closed = p ? (int)p->side_closed : 0;
}

void server_panel_set_layout(ServerPanel* p, int side_w, int closed) {
    if (!p) return;
    p->side_w = side_w > 0 ? side_w : 0;
    p->side_closed = (unsigned)closed & ((1u << SP_SIDE_GROUPS) - 1);
}

static void format_uptime(double s, char* out, size_t n) {
    long t = (long)s;
    if (t < 60) snprintf(out, n, "%lds", t);
    else if (t < 3600) snprintf(out, n, "%ldm %02lds", t / 60, t % 60);
    else snprintf(out, n, "%ldh %02ldm", t / 3600, t / 60 % 60);
}

// masked: il token a schermo solo in parte (chi guarda lo schermo non lo legge); la copia è completa
static void example_text(ServerPanel* p, char* out, size_t n, bool masked) {
    const char* url = p->srv ? p->url : "http://127.0.0.1:8484/api/v1";
    char auth[120] = "";
    if (g_settings.server_users)
        snprintf(auth, sizeof(auth), " -u user:password");
    else if (token_required() && p->token[0])
        snprintf(auth, sizeof(auth), " -H \"Authorization: Bearer %.*s%s\"", masked ? 8 : 64, p->token, masked ? "\xe2\x80\xa6" : "");
    snprintf(out, n, "curl %s/query -H \"Content-Type: application/json\"%s -d \"{\\\"sql\\\": \\\"SHOW DATABASES\\\"}\"", url, auth);
}

static void draw_toolbar(ServerPanel* p, int W) {
    PlatformWindow* win = p->win;
    bool running = p->srv != NULL;
    platform_fill_rect(win, (Rect){0, p->top, W, SP_TOOLBAR_H}, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){0, p->top + SP_TOOLBAR_H - 1, W, 1}, TH_BORDER);
    int cy = p->top + SP_TOOLBAR_H / 2;
    ui_icon_logo(win, 30, cy, 26);
    int ty = ui_text_y(win, (Rect){0, p->top, 0, SP_TOOLBAR_H}, 16, FONT_UI_BOLD);
    int nw = platform_draw_text_ex(win, SV_NAME, -1, (Point){52, ty}, TH_TEXT, 16, FONT_UI_BOLD);
    char ver[32];
    snprintf(ver, sizeof(ver), "v%s", SV_VERSION_STR);
    Rect vr = { 52 + nw + 8, cy - 9, platform_measure_text_ex(win, ver, -1, TH_FONT_SMALL, FONT_MONO) + 12, 18 };
    platform_fill_rect_rounded(win, vr, TH_ELEVATED, 9);
    platform_draw_text_ex(win, ver, -1, (Point){vr.x + 6, ui_text_y(win, vr, TH_FONT_SMALL, FONT_MONO)}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_MONO);

    // pulsanti: avvia / ferma, copia indirizzo (come Run e Run statement)
    int x = vr.x + vr.w + 24;
    // i colori dei pulsanti si prendono dal tema quando si imposta lo stile: rifatto a ogni disegno, così seguono un
    // cambio di tema (prima "Copy address" e "Open SQL editor" restavano neri nel tema chiaro)
    if (p->btn_copy) button_set_style(p->btn_copy, p->btn_copy->style);
    if (p->btn_admin) button_set_style(p->btn_admin, p->btn_admin->style);
    Button* t = p->btn_toggle;
    if (t) {
        button_set_label(t, running ? "Stop server" : "Start server");
        button_set_style(t, running ? BUTTON_STYLE_SECONDARY : BUTTON_STYLE_PRIMARY);
        button_set_icon(t, running ? BUTTON_ICON_STOP : BUTTON_ICON_PLAY, running ? TH_ERROR : (Color){0, 0, 0, 0});
        int w = button_preferred_width(t, win);
        t->base.bounds = (Rect){x, cy - 16, w, 32};
        widget_draw((Widget*)t, win);
        x += w + 8;
    }
    if (p->btn_copy) {
        button_set_label(p->btn_copy, p->flash_hit == HIT_COPY_URL && p->flash_until ? "Copied" : "Copy address");
        button_set_enabled(p->btn_copy, running);
        int w = button_preferred_width(p->btn_copy, win);
        p->btn_copy->base.bounds = (Rect){x, cy - 16, w, 32};
        widget_draw((Widget*)p->btn_copy, win);
        x += w;
    }
    if (p->btn_admin) {                                    // le pagine di amministrazione: a server fermo il clic prima lo avvia
        x += 8;
        int w = button_preferred_width(p->btn_admin, win);
        p->btn_admin->base.bounds = (Rect){x, cy - 16, w, 32};
        widget_draw((Widget*)p->btn_admin, win);
        x += w;
    }

    // a destra: la pillola dello stato (come quella del database); Server/Database sta nella barra dei menu
    int right = W - 16;
    char st[96];
    if (running) snprintf(st, sizeof(st), tr("%s \xc2\xb7 port %d"), tr(p->stats.busy ? "Busy" : "Running"), g_settings.server_port);
    else snprintf(st, sizeof(st), "%s", tr(p->error[0] ? tr("Not running") : "Stopped"));
    int sw = platform_measure_text_ex(win, st, -1, TH_FONT_UI, FONT_UI_BOLD);
    Rect pill = { right - (sw + 40), cy - 15, sw + 40, 30 };
    if (pill.x > x + 16) {
        ui_round_box(win, pill, TH_ELEVATED, TH_BORDER_STRONG, 15);
        Color dot = running ? (p->stats.busy ? TH_WARNING : TH_SUCCESS) : p->error[0] ? TH_ERROR : TH_TEXT_FAINT;
        ui_circle(win, pill.x + 17, cy, 4, dot);
        platform_draw_text_ex(win, st, -1, (Point){pill.x + 28, ui_text_y(win, pill, TH_FONT_UI, FONT_UI_BOLD)},
                              running ? TH_TEXT : TH_TEXT_DIM, TH_FONT_UI, FONT_UI_BOLD);
    }
}

// un punto della colonna delle opzioni nascosto dallo scorrimento (sotto l'intestazione o il piè di pagina)
static bool side_hidden(const ServerPanel* p, int x, int y) {
    return x < p->side_view.x + p->side_view.w && !in_rect(p->side_view, x, y);
}

static void draw_sidebar(ServerPanel* p, int SW, int H) {
    PlatformWindow* win = p->win;
    int top = p->top + SP_TOOLBAR_H, bottom = H - SP_FOOTER_H;
    platform_fill_rect(win, (Rect){0, top, SW, bottom - top}, TH_SURFACE);
    Rect hdr = { 0, top, SW - 1, SP_HEADER_H };
    platform_draw_text_ex(win, tr("SERVER"), -1, (Point){18, ui_text_y(win, hdr, TH_FONT_SMALL, FONT_UI_BOLD)}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    platform_fill_rect(win, (Rect){SW - 1, top, 1, bottom - top}, TH_BORDER);
    if (p->side_hover || p->side_drag)                     // il bordo si accende: si vede dove afferrarlo
        platform_fill_rect(win, (Rect){SW - 2, top, 3, bottom - top}, p->side_drag ? TH_ACCENT : TH_BORDER_STRONG);
    // le opzioni scorrono sotto l'intestazione "SERVER" quando la finestra è bassa
    p->side_view = (Rect){ 0, top + SP_HEADER_H, SW - 1, SV_MAX(0, bottom - top - SP_HEADER_H) };
    p->side_scroll = SV_CLAMP(p->side_scroll, 0, SV_MAX(0, p->side_content - p->side_view.h));
    platform_set_clip(win, p->side_view);

    int x = 32, w = SW - 50, y0 = top + SP_HEADER_H + 4, y = y0 - p->side_scroll;
    char buf[64], lb[200];
    // i campi si mostrano solo se il loro gruppo è aperto (li riaccende il disegno)
    if (p->port_edit) p->port_edit->base.visible = false;
    if (p->web_edit) p->web_edit->base.visible = false;
    bool running = p->srv != NULL;

    if (side_group(p, 0, "Connection", SW, &y)) {
        int gy = y;
        // indirizzi
        y = section_label(win, "ADDRESS", x, y);
        if (running) {
            int cw = link_w(p, "Copy");
            ui_text_clipped(win, p->url, x, y + 4, w - cw - 4, TH_ACCENT_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
            link_btn(p, HIT_COPY_URL, (Rect){x + w - cw, y, cw, 24}, "Copy", true);
            y += 26;
            if (p->lan_url[0]) {
                ui_text_clipped(win, p->lan_url, x, y + 4, w - cw - 4, TH_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
                link_btn(p, HIT_COPY_LAN, (Rect){x + w - cw, y, cw, 24}, "Copy", true);
                y += 26;
            }
            if (p->mysql_addr[0]) {
                ui_text_clipped(win, p->mysql_addr, x, y + 4, w - cw - 4, TH_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
                link_btn(p, HIT_COPY_MYSQL, (Rect){x + w - cw, y, cw, 24}, "Copy", true);
                y += 26;
            }
            if (p->error[0])                                // un servizio che non è partito
                y += text_wrap(win, p->error, x, y + 4, w, TH_ERROR_TEXT, TH_FONT_SMALL + 1) + 2;
        } else {
            y += text_wrap(win, p->error[0] ? p->error : "Not running. Press F5 or Start server.", x, y + 4, w,
                           p->error[0] ? TH_ERROR_TEXT : TH_TEXT_FAINT, TH_FONT_SMALL + 1) + 2;
        }
        if (p->error[0] && p->fix_port) {                   // P4.22: la porta occupata si cambia con un clic
            char ub[48];
            snprintf(ub, sizeof(ub), tr("Use port %d instead"), p->fix_port);
            link_btn(p, HIT_USE_PORT, (Rect){x - 8, y + 2, link_w(p, ub), 24}, ub, true);
            if (p->fix_pid) {                               // la tiene un SegVault aperto prima (un'altra finestra, un server)
                char sb[64];
                snprintf(sb, sizeof(sb), "%s", tr("Stop the other SegVault"));
                link_btn(p, HIT_STOP_OTHER, (Rect){x - 8 + link_w(p, ub) + 4, y + 2, link_w(p, sb), 24}, sb, true);
            }
            y += 28;
        }
        y += 14;

        // opzioni
        y = section_label(win, "PORT", x, y);
        snprintf(buf, sizeof(buf), "%d", g_settings.server_port);
        if (p->port_edit && !line_edit_focused(p->port_edit) && strcmp(p->port_edit->text, buf)) line_edit_set_text(p->port_edit, buf);
        stepper(p, HIT_PORT_MINUS, HIT_PORT_PLUS, (Rect){x, y, SV_MIN(w, 170), 28}, buf, p->port_edit ? (Widget*)p->port_edit : NULL);
        y += 28 + 16;

        y = section_label(win, "REACHABLE FROM", x, y);
        segmented(p, HIT_ACCESS_LOCAL, (Rect){x, y, w, 28}, "This computer", "Local network", g_settings.server_lan ? 1 : 0, true);
        y += 28 + 16;
        group_guide(win, gy, y);
    }

    if (side_group(p, 1, "Access", SW, &y)) {
        int gy = y;
        y = section_label(win, "TOKEN", x, y);
        bool forced = g_settings.server_lan || g_settings.server_cors;
        segmented(p, HIT_TOKEN_OFF, (Rect){x, y, w, 28}, "Off", forced ? "Required (forced)" : "Required", token_required() ? 1 : 0, !forced);
        y += 28 + 4;
        if (token_required() && p->token[0]) {
            int cw = link_w(p, "Copy"), nw2 = link_w(p, "New");
            char shown[40];
            snprintf(shown, sizeof(shown), "%.10s\xe2\x80\xa6", p->token);
            ui_text_clipped(win, shown, x, y + 5, w - cw - nw2 - 8, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
            link_btn(p, HIT_COPY_TOKEN, (Rect){x + w - cw - nw2 - 2, y, cw, 24}, "Copy", true);
            link_btn(p, HIT_NEW_TOKEN, (Rect){x + w - nw2, y, nw2, 24}, "New", true);
            y += 26;
        }
        y += 12;

        if (p->root_pw[0] && !token_required() && !g_settings.server_users) {   // P4.21
            y = section_label(win, "ROOT PASSWORD", x, y);
            int cw = link_w(p, "Copy");
            char shown[40];
            snprintf(shown, sizeof(shown), "%.4s\xe2\x80\xa6", p->root_pw);
            ui_text_clipped(win, shown, x, y + 5, w - cw - 4, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
            link_btn(p, HIT_COPY_ROOTPW, (Rect){x + w - cw, y, cw, 24}, "Copy", true);
            y += 26;
            y += text_wrap(win, "For MySQL clients and apps (user root). Your own account on this computer logs in without it "
                                "where the system can tell (Unix socket; local TCP on Linux).", x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
            y += 12;
        }
        y = section_label(win, "USER LOGIN", x, y);
        segmented(p, HIT_USERS_OFF, (Rect){x, y, w, 28}, "Off", "Required", g_settings.server_users ? 1 : 0, true);
        y += 28 + 4;
        if (g_settings.server_users) {
            int nu = 0;
            if (!running) { DbUserInfo tmp[1]; nu = db_list_users(tmp, 1); }
            y += text_wrap(win, running || nu ? "Apps send user:password (HTTP Basic); the token, if set, still gives full access."
                                              : "No users yet: create them in Settings \xe2\x80\xba Users & permissions.",
                           x, y + 2, w, running || nu ? TH_TEXT_FAINT : TH_WARNING, TH_FONT_SMALL) + 2;
        }
        y += 12;
        group_guide(win, gy, y);
    }

    if (side_group(p, 2, "API and database", SW, &y)) {
        int gy = y;
        y = section_label(win, "MYSQL PROTOCOL", x, y);
        snprintf(lb, sizeof(lb), tr("Port %d"), g_settings.server_mysql_port);
        segmented(p, HIT_MYSQL_OFF, (Rect){x, y, w, 28}, "Off", lb, g_settings.server_mysql ? 1 : 0, true);
        y += 28 + 4;
        if (g_settings.server_mysql) {
            snprintf(lb, sizeof(lb), tr("PHP, Python, Java and the mysql client connect as to MySQL: host 127.0.0.1, port %d, "
                     "a user from Users & permissions (or root with the token as password)."), g_settings.server_mysql_port);
            y += text_wrap(win, lb, x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
        }
        y += 12;

        y = section_label(win, "WEB APPS (CORS)", x, y);
        segmented(p, HIT_CORS_OFF, (Rect){x, y, w, 28}, "Same origin", "Any origin", g_settings.server_cors ? 1 : 0, true);
        y += 28 + 16;

        y = section_label(win, "TIME LIMIT", x, y);
        if (g_settings.server_timeout) snprintf(buf, sizeof(buf), "%d s", g_settings.server_timeout);
        else snprintf(buf, sizeof(buf), "none");
        stepper(p, HIT_TIME_MINUS, HIT_TIME_PLUS, (Rect){x, y, SV_MIN(w, 170), 28}, buf, NULL);
        y += 28 + 16;
        group_guide(win, gy, y);
    }

    if (side_group(p, 3, "Websites", SW, &y)) {
        int gy = y;
        // sito servito insieme all'API (stessa origine: niente CORS), come la htdocs di XAMPP
        y = section_label(win, "WEB FOLDER", x, y);
        int bw = link_w(p, "Browse\xe2\x80\xa6");
        link_btn(p, HIT_BROWSE_WEB, (Rect){x + w - bw, y + 2, bw, 24}, "Browse\xe2\x80\xa6", true);
        if (p->web_edit) {
            side_field(p, (Widget*)p->web_edit, (Rect){x, y, w - bw - 4, 28}, p->web_edit->text);
        }
        y += 28 + 4;
        if (p->web_dir[0]) {
            int ow = link_w(p, "Open site"), cw2 = link_w(p, "Clear");
            if (running) {
                link_btn(p, HIT_OPEN_SITE, (Rect){x - 8, y, ow, 24}, "Open site", true);
                ui_text_clipped(win, p->site_url, x + ow, y + 5, w - ow - cw2 - 8, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
            } else platform_draw_text_ex(win, tr("Served at / when running"), -1, (Point){x, y + 5}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
            link_btn(p, HIT_CLEAR_WEB, (Rect){x + w - cw2, y, cw2, 24}, "Clear", true);
            y += 26;
        } else {
            platform_draw_text_ex(win, tr("Enter a folder to serve a website"), -1, (Point){x, y + 3}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
            y += 22;
        }
        y += 12;

        // PHP nella cartella web (come Apache + PHP di XAMPP)
        y = section_label(win, "PHP", x, y);
        segmented(p, HIT_PHP_OFF, (Rect){x, y, w, 28}, "Off", "Run .php files", g_settings.server_php ? 1 : 0, true);
        y += 28 + 4;
        if (g_settings.server_php) {
            char msg[800];
            if (running && p->php_desc[0])
                snprintf(msg, sizeof(msg), "%s. Pretty URLs go to index.php; PHP warnings appear in the request log.%s", p->php_desc,
                         g_settings.server_mysql ? "" : tr(" Turn the MySQL protocol on so scripts reach the database (mysqli, PDO)."));
            else
                snprintf(msg, sizeof(msg), "php-cgi is looked for in a php folder next to SegVault, the PATH, C:\\xampp\\php "
                         "(or set php_cgi=PATH in server.ini).%s", g_settings.server_mysql ? "" : tr(" Scripts reach the database through the MySQL protocol."));
            y += text_wrap(win, msg, x, y + 2, w, !g_settings.server_mysql && running ? TH_WARNING : TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
            int ew = link_w(p, "Edit php.ini");
            link_btn(p, HIT_EDIT_PHPINI, (Rect){x - 8, y, ew, 24}, "Edit php.ini", true);
            y += 26;
        }
        y += 12;

        // siti per cartella (www/blog -> blog.localhost) e cruscotto
        if (p->web_dir[0] || p->n_sites) {
            char msg[300];
            snprintf(msg, sizeof(msg), "Every folder of the web folder is a site: http://NAME.localhost:%d (Laravel: its public/). "
                     "Dev servers: site.NAME=http://127.0.0.1:5173 in server.ini.", g_settings.server_port);
            y += text_wrap(win, msg, x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
            if (running) {
                int dw = link_w(p, "All sites");
                link_btn(p, HIT_OPEN_DASH, (Rect){x - 8, y, dw, 24}, "All sites", true);
                y += 26;
            }
            y += 12;
        }

        // HTTPS con la CA locale (come Laragon / mkcert)
        y = section_label(win, "HTTPS", x, y);
        snprintf(lb, sizeof(lb), tr("Port %d + HTTP/2"), g_settings.server_https_port);
        segmented(p, HIT_HTTPS_OFF, (Rect){x, y, w, 28}, "Off", lb, g_settings.server_https ? 1 : 0, true);
        y += 28 + 4;
        if (g_settings.server_https) {
            int tw = link_w(p, "Trust certificate");
            if (running && p->https_url[0]) {
                int ow = link_w(p, "Open");
                link_btn(p, HIT_OPEN_HTTPS, (Rect){x - 8, y, ow, 24}, "Open", true);
                ui_text_clipped(win, p->https_url, x + ow - 4, y + 5, w - ow - tw - 4, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
            }
            link_btn(p, HIT_TRUST_CA, (Rect){x + w - tw, y, tw, 24}, "Trust certificate", true);
            y += 26;
            snprintf(lb, sizeof(lb), "Every site also answers on https://NAME.localhost:%d with a certificate from a local authority "
                     "(DATA/certs/ca.crt). Trust it once and browsers open the sites without warnings.", g_settings.server_https_port);
            y += text_wrap(win, p->trust_msg[0] ? p->trust_msg : lb, x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
        }
        y += 12;

        // cattura delle email (come Mailpit)
        y = section_label(win, "MAIL CATCHER", x, y);
        snprintf(lb, sizeof(lb), tr("SMTP port %d"), g_settings.server_mail_port);
        segmented(p, HIT_MAIL_OFF, (Rect){x, y, w, 28}, "Off", lb, g_settings.server_mail ? 1 : 0, true);
        y += 28 + 4;
        if (g_settings.server_mail) {
            if (running && p->mail_url[0]) {
                char lbl[48];
                snprintf(lbl, sizeof(lbl), tr("Open inbox (%d)"), p->mail_count);
                int mw = link_w(p, lbl);
                link_btn(p, HIT_OPEN_MAIL, (Rect){x - 8, y, mw, 24}, lbl, true);
                y += 26;
                // gli ultimi messaggi: un clic apre quello nella pagina della posta
                for (int i = 0; i < p->n_mail_last; i++) {
                    const SvMailItem* m = &p->mail_last[i];
                    Rect r = {x - 8, y, w + 8, 22};
                    p->hit[HIT_MAIL0 + i] = r;
                    if (in_rect(r, p->mx, p->my)) platform_fill_rect_rounded(win, r, TH_HOVER, 5);
                    int sx = x;
                    if (m->site[0]) {
                        char st[72];
                        snprintf(st, sizeof(st), "[%s]", m->site);
                        ui_text_clipped(win, st, sx, y + 4, w / 3, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
                        sx += platform_measure_text_ex(win, st, -1, TH_FONT_SMALL, FONT_UI) + 6;
                        if (sx > x + w / 3 + 6) sx = x + w / 3 + 6;
                    }
                    ui_text_clipped(win, m->subject[0] ? m->subject : tr("(no subject)"), sx, y + 4, x + w - sx, TH_TEXT_MUTED,
                                    TH_FONT_SMALL, FONT_UI);
                    y += 22;
                }
                for (int i = p->n_mail_last; i < 5; i++) p->hit[HIT_MAIL0 + i] = (Rect){0, 0, 0, 0};
                y += 4;
            }
            snprintf(lb, sizeof(lb), tr("Apps send mail to 127.0.0.1:%d (any user and password, no TLS); PHP mail() goes there by itself. "
                     "Nothing leaves this computer."), g_settings.server_mail_port);
            y += text_wrap(win, lb, x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
        }
        y += 12;
        group_guide(win, gy, y);
    }

    if (side_group(p, 4, "General", SW, &y)) {
        int gy = y;
        // avvio con il computer: l'app parte nell'area di notifica con il server acceso
        y = section_label(win, "START WITH THE COMPUTER", x, y);
        bool auto_on = platform_autostart_get();
        segmented(p, HIT_AUTO_OFF, (Rect){x, y, w, 28}, "Off", "In the tray", auto_on ? 1 : 0, true);
        y += 28 + 4;
        y += text_wrap(win, auto_on ? "At login SegVault starts hidden in the notification area with the server on (same data folder)."
                                    : "Start SegVault at login, hidden in the notification area, with the server on.",
                       x, y + 2, w, TH_TEXT_FAINT, TH_FONT_SMALL) + 2;
        y += 12;

        // prova rapida
        y = section_label(win, "TRY IT", x, y);
        char ex[400];
        example_text(p, ex, sizeof(ex), true);
        int cw = link_w(p, "Copy curl");
        y += text_wrap(win, ex, x, y + 2, w, TH_TEXT_MUTED, TH_FONT_SMALL) + 2;
        link_btn(p, HIT_COPY_EXAMPLE, (Rect){x - 8, y, cw, 24}, "Copy curl", true);
        y += 30;
        group_guide(win, gy, y);
    }
    platform_draw_text_ex(win, running ? tr("Option changes restart the server") : tr("Saved in settings.ini"), -1,
                          (Point){x, y}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    y += 28;
    p->side_content = y + p->side_scroll - y0 + 4;
    // barra di scorrimento sottile quando le opzioni non entrano
    Rect sv = p->side_view;
    if (p->side_content > sv.h && sv.h > 40) {
        int th = SV_MAX(30, sv.h * sv.h / p->side_content);
        int ty = sv.y + (sv.h - th) * p->side_scroll / SV_MAX(1, p->side_content - sv.h);
        platform_fill_rect_rounded(win, (Rect){SW - 7, ty + 2, 4, th - 4}, TH_BORDER_STRONG, 2);
    }
    platform_reset_clip(win);
}

// schede Requests / Monitor nell'intestazione; ritorna la x dopo le schede
static int draw_tabs(ServerPanel* p, int x0, Rect st) {
    PlatformWindow* win = p->win;
    static const char* const T[3] = { "SITES", "REQUESTS", "MONITOR" };
    static const int TAB[3] = { 2, 0, 1 }, HIT[3] = { HIT_TAB_SITES, HIT_TAB_REQ, HIT_TAB_MON };
    int x = x0 + 10;
    for (int i = 0; i < 3; i++) {
        int w = platform_measure_text_ex(win, tr(T[i]), -1, TH_FONT_SMALL, FONT_UI_BOLD) + 20;
        Rect r = { x, st.y + 7, w, st.h - 14 };
        p->hit[HIT[i]] = r;
        bool on = p->tab == TAB[i], hov = in_rect(r, p->mx, p->my);
        if (on || hov) platform_fill_rect_rounded(win, r, on ? TH_ACCENT_SOFT : TH_HOVER, 6);
        platform_draw_text_ex(win, tr(T[i]), -1, (Point){r.x + 10, ui_text_y(win, r, TH_FONT_SMALL, FONT_UI_BOLD)},
                              on ? TH_ACCENT_TEXT : TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        x += w + 4;
    }
    return x + 10;
}

// ── pagina Monitor ──────────────────────────────────────────────

static void fmt_count(double v, char* out, size_t n) {
    if (v >= 1e6) snprintf(out, n, "%.1fM", v / 1e6);
    else if (v >= 1e4) snprintf(out, n, "%.1fk", v / 1e3);
    else if (v == (double)(long long)v) snprintf(out, n, "%lld", (long long)v);
    else snprintf(out, n, "%.1f", v);
}

static void fmt_bytes(double b, char* out, size_t n) {
    if (b < 1024) snprintf(out, n, "%.0f B", b);
    else if (b < 1024.0 * 1024) snprintf(out, n, "%.1f KB", b / 1024);
    else if (b < 1024.0 * 1024 * 1024) snprintf(out, n, "%.1f MB", b / (1024.0 * 1024));
    else snprintf(out, n, "%.2f GB", b / (1024.0 * 1024 * 1024));
}

// riquadro con un numero: etichetta, valore grande, dettaglio
static void stat_tile(PlatformWindow* win, Rect r, const char* label, const char* value, const char* detail, Color vc) {
    ui_round_box(win, r, TH_SURFACE, TH_BORDER, 8);
    platform_draw_text_ex(win, tr(label), -1, (Point){r.x + 14, r.y + 12}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    platform_draw_text_ex(win, value, -1, (Point){r.x + 14, r.y + 32}, vc, 22, FONT_UI_BOLD);
    if (detail) ui_text_clipped(win, tr(detail), r.x + 14, r.y + r.h - 22, r.w - 28, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
}

// scala "bella" per l'asse: 1, 2, 5 x 10^k sopra il massimo
static double nice_max(double v) {
    if (v <= 0) return 1;
    double p = 1;
    while (p * 10 <= v) p *= 10;
    while (p > v) p /= 10;
    double m = v / p;
    return (m <= 1 ? 1 : m <= 2 ? 2 : m <= 5 ? 5 : 10) * p;
}

// griglia orizzontale discreta con 3 valori sull'asse
static void chart_grid(PlatformWindow* win, Rect plot, double max, const char* unit) {
    for (int k = 0; k <= 2; k++) {
        int y = plot.y + plot.h - plot.h * k / 2;
        platform_fill_rect(win, (Rect){plot.x, y, plot.w, 1}, k ? ui_alpha(TH_BORDER, 140) : TH_BORDER_STRONG);
        char t[32];
        double v = max * k / 2;
        if (v == (double)(long long)v) snprintf(t, sizeof(t), "%lld%s", (long long)v, k == 2 ? unit : "");
        else snprintf(t, sizeof(t), "%.1f%s", v, k == 2 ? unit : "");
        int tw = platform_measure_text_ex(win, t, -1, TH_FONT_SMALL, FONT_MONO);
        platform_draw_text_ex(win, t, -1, (Point){plot.x - tw - 8, y - 7}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_MONO);
    }
    platform_draw_text_ex(win, tr("2 min ago"), -1, (Point){plot.x, plot.y + plot.h + 6}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    int nw = platform_measure_text_ex(win, tr("now"), -1, TH_FONT_SMALL, FONT_UI);
    platform_draw_text_ex(win, tr("now"), -1, (Point){plot.x + plot.w - nw, plot.y + plot.h + 6}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
}

static void legend_item(PlatformWindow* win, int* x, int y, Color c, const char* t, bool dot) {
    if (dot) ui_circle(win, *x + 5, y + 7, 4, c);
    else platform_fill_rect_rounded(win, (Rect){*x, y + 2, 10, 10}, c, 3);
    *x += 16;
    *x += platform_draw_text_ex(win, t, -1, (Point){*x, y}, TH_TEXT_MUTED, TH_FONT_SMALL, FONT_UI) + 14;
}

// indice del secondo sotto il mouse nel grafico (-1 = fuori)
static int chart_hover(ServerPanel* p, Rect plot) {
    if (!in_rect((Rect){plot.x, plot.y - 4, plot.w, plot.h + 8}, p->mx, p->my)) return -1;
    int i = (p->mx - plot.x) * MON_SECS / SV_MAX(1, plot.w);
    return SV_CLAMP(i, 0, MON_SECS - 1);
}

static void tooltip(PlatformWindow* win, int x, int y, const char* l1, const char* l2, Rect bounds) {
    int w = SV_MAX(platform_measure_text_ex(win, l1, -1, TH_FONT_SMALL + 1, FONT_UI_BOLD), platform_measure_text_ex(win, l2, -1, TH_FONT_SMALL + 1, FONT_UI)) + 20;
    Rect r = { x + 12, y - 48, w, 44 };
    if (r.x + r.w > bounds.x + bounds.w) r.x = x - 12 - w;
    if (r.y < bounds.y) r.y = y + 12;
    platform_fill_rect_rounded(win, (Rect){r.x - 1, r.y + 2, r.w + 2, r.h + 2}, ui_alpha(TH_BG, 150), 7);
    ui_round_box(win, r, TH_ELEVATED, TH_BORDER_STRONG, 6);
    platform_draw_text_ex(win, l1, -1, (Point){r.x + 10, r.y + 6}, TH_TEXT, TH_FONT_SMALL + 1, FONT_UI_BOLD);
    platform_draw_text_ex(win, l2, -1, (Point){r.x + 10, r.y + 24}, TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI);
}

// al passaggio del mouse sui pulsanti della barra: perché "Copy address" è spento, cosa fa "Admin pages"
static void draw_toolbar_tip(ServerPanel* p, int W, int H) {
    bool running = p->srv != NULL;
    Rect all = { 0, p->top, W, H - p->top };      // sopra il pannello c'è la barra dei menu, che lo coprirebbe
    if (p->btn_copy && !running && in_rect(p->btn_copy->base.bounds, p->mx, p->my))   // porta e prefisso si sanno solo dopo l'avvio
        tooltip(p->win, p->mx, p->my, tr("Server stopped"), tr("Start it to copy the API address"), all);
    else if (p->btn_admin && in_rect(p->btn_admin->base.bounds, p->mx, p->my))
        tooltip(p->win, p->mx, p->my, tr("Admin pages"),
                tr(running ? "Opens a one-time sign-in link in the browser" : "Starts the server, then opens a one-time sign-in link"), all);
}

static void draw_monitor(ServerPanel* p, int x0, int cw, int top, int bottom) {
    PlatformWindow* win = p->win;
    bool running = p->srv != NULL;
    if (!running) {
        int ccx = x0 + cw / 2, ccy = top + (bottom - top) / 2 - 30;
        const char* t = "Server stopped";
        int tw = platform_measure_text_ex(win, t, -1, TH_FONT_UI + 2, FONT_UI_BOLD);
        platform_draw_text_ex(win, t, -1, (Point){ccx - tw / 2, ccy}, TH_TEXT_MUTED, TH_FONT_UI + 2, FONT_UI_BOLD);
        const char* d = "Start it (F5) to watch requests, response times and the engine live";
        int dw = platform_measure_text_ex(win, d, -1, TH_FONT_UI, FONT_UI);
        platform_draw_text_ex(win, d, -1, (Point){ccx - dw / 2, ccy + 28}, TH_TEXT_DIM, TH_FONT_UI, FONT_UI);
        return;
    }
    // aggregati: ultimi 10 s (ritmo) e 60 s (tempi, errori)
    double r10 = 0, r60 = 0, e60 = 0, ms60 = 0, rows60 = 0, peak = 0;
    for (int i = 0; i < MON_SECS; i++) {
        const SvBucket* b = &p->series[i];
        if (i >= MON_SECS - 10) r10 += b->requests;
        if (i >= MON_SECS - 60) { r60 += b->requests; e60 += b->errors; ms60 += b->total_ms; rows60 += (double)b->rows; }
        if (b->requests > peak) peak = b->requests;
    }
    // p95 dei tempi dalle ultime richieste del registro
    double lat[SV_LOG_MAX];
    int nl = 0;
    for (int i = 0; i < p->nlog && nl < SV_LOG_MAX; i++) lat[nl++] = p->log[i].ms;
    for (int a = 1; a < nl; a++) for (int b = a; b > 0 && lat[b] < lat[b - 1]; b--) { double t = lat[b]; lat[b] = lat[b - 1]; lat[b - 1] = t; }
    double p95 = nl ? lat[(int)((nl - 1) * 0.95)] : 0;

    int pad = 16, x = x0 + pad, w = cw - pad * 2, y = top + pad;
    // ── riquadri ──
    char v[6][32], d[6][64];
    snprintf(v[0], 32, "%.1f", r10 / 10.0);                       snprintf(d[0], 64, "peak %.0f/s in 2 min", peak);
    snprintf(v[1], 32, "%.1f ms", r60 ? ms60 / r60 : 0.0);         snprintf(d[1], 64, tr("p95 %.1f ms (last %d)"), p95, nl);
    snprintf(v[2], 32, "%.1f%%", r60 ? 100.0 * e60 / r60 : 0.0);  snprintf(d[2], 64, tr("%.0f in the last minute"), e60);
    fmt_count(rows60, v[3], 32);                                   snprintf(d[3], 64, tr("rows sent in the last minute"));
    snprintf(v[4], 32, "%d", p->stats.connections);                snprintf(d[4], 64, "%s", p->stats.busy ? tr("engine busy now") : tr("engine idle"));
    double hit = p->have_es && p->es.pool_requests ? 100.0 * (double)p->es.pool_hits / (double)p->es.pool_requests : 100.0;
    snprintf(v[5], 32, "%.1f%%", hit);                             snprintf(d[5], 64, tr("page cache hits"));
    static const char* const L[6] = { "REQUESTS / S", "AVG RESPONSE", "ERRORS", "ROWS / MIN", "CONNECTIONS", "CACHE" };
    int cols = cw >= 980 ? 6 : 3, tw = (w - (cols - 1) * 10) / cols, th = 92;
    for (int i = 0; i < 6; i++) {
        Rect r = { x + (i % cols) * (tw + 10), y + (i / cols) * (th + 10), tw, th };
        Color vc = i == 2 && e60 > 0 ? TH_ERROR_TEXT : TH_TEXT;
        stat_tile(win, r, L[i], v[i], d[i], vc);
    }
    y += (6 / cols) * (th + 10) + 8;

    // ── grafici: un asse ciascuno ──
    int remain = bottom - y - pad;
    int ch = SV_MAX(110, SV_MIN(200, (remain - 230) / 2));
    // 1. richieste al secondo (errori in rosso nella stessa barra)
    platform_draw_text_ex(win, tr("Requests per second"), -1, (Point){x, y}, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
    int lx = x + w - 160;
    legend_item(win, &lx, y + 2, TH_ACCENT, "ok", false);
    legend_item(win, &lx, y + 2, TH_ERROR, "errors", false);
    y += 26;
    Rect plot = { x + 44, y, w - 44, ch };
    p->chart_req = plot;
    double maxr = nice_max(peak);
    chart_grid(win, plot, maxr, "");
    float bw = (float)plot.w / MON_SECS;
    for (int i = 0; i < MON_SECS; i++) {
        const SvBucket* b = &p->series[i];
        if (!b->requests) continue;
        int bx = plot.x + (int)(i * bw), bwi = SV_MAX(1, (int)bw - 1);
        int hok = (int)((double)(b->requests - b->errors) / maxr * plot.h), her = (int)((double)b->errors / maxr * plot.h);
        if (b->requests && hok + her < 2) hok = 2;
        int base = plot.y + plot.h;
        if (hok) platform_fill_rect(win, (Rect){bx, base - hok, bwi, hok}, TH_ACCENT);
        if (her) platform_fill_rect(win, (Rect){bx, base - hok - her - (hok ? 1 : 0), bwi, her}, TH_ERROR);
    }
    y += ch + 30;
    // 2. tempo di risposta: media (linea) e massimo (punti) per secondo
    platform_draw_text_ex(win, tr("Response time"), -1, (Point){x, y}, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
    lx = x + w - 170;
    legend_item(win, &lx, y + 2, TH_ACCENT, "average", false);
    legend_item(win, &lx, y + 2, TH_TEXT_DIM, "slowest", true);
    y += 26;
    Rect pl2 = { x + 44, y, w - 44, ch };
    p->chart_lat = pl2;
    double maxl = 0;
    for (int i = 0; i < MON_SECS; i++) if (p->series[i].max_ms > maxl) maxl = p->series[i].max_ms;
    maxl = nice_max(maxl);
    chart_grid(win, pl2, maxl, " ms");
    float px = -1, py = 0;
    for (int i = 0; i < MON_SECS; i++) {
        const SvBucket* b = &p->series[i];
        float cx = (float)pl2.x + ((float)i + 0.5f) * bw;
        if (!b->requests) { px = -1; continue; }
        float cy = (float)(pl2.y + pl2.h) - (float)(b->total_ms / b->requests / maxl * pl2.h);
        if (px >= 0) ui_line(win, px, py, cx, cy, 2, TH_ACCENT);
        else ui_circle(win, (int)cx, (int)cy, 2, TH_ACCENT);
        int my = pl2.y + pl2.h - (int)(b->max_ms / maxl * pl2.h);
        if (b->max_ms > b->total_ms / b->requests * 1.05) ui_circle(win, (int)cx, my, 3, TH_TEXT_DIM);
        px = cx; py = cy;
    }
    y += ch + 30;

    // ── in basso: richieste più lente e motore ──
    int colw = (w - 16) / 2, by = y, bh = bottom - by - pad;
    if (bh > 60) {
        // richieste più lente (dal registro)
        Rect a = { x, by, colw, bh };
        ui_round_box(win, a, TH_SURFACE, TH_BORDER, 8);
        platform_draw_text_ex(win, tr("SLOWEST RECENT REQUESTS"), -1, (Point){a.x + 14, a.y + 12}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        int idx[SV_LOG_MAX], n = 0;
        for (int i = 0; i < p->nlog; i++) idx[n++] = i;
        for (int i = 1; i < n; i++) for (int k = i; k > 0 && p->log[idx[k]].ms > p->log[idx[k - 1]].ms; k--) { int t = idx[k]; idx[k] = idx[k - 1]; idx[k - 1] = t; }
        int rowy = a.y + 34;
        for (int i = 0; i < n && rowy + 20 <= a.y + a.h - 6; i++, rowy += 22) {
            const SvLogEntry* e = &p->log[idx[i]];
            char ms[24], who[80];
            snprintf(ms, sizeof(ms), "%.1f ms", e->ms);
            snprintf(who, sizeof(who), "%s", e->user[0] ? e->user : e->client);
            platform_draw_text_ex(win, ms, -1, (Point){a.x + 14, rowy}, e->status >= 400 ? TH_ERROR_TEXT : TH_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
            ui_text_clipped(win, who, a.x + 92, rowy, 90, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
            ui_text_clipped(win, e->detail[0] ? e->detail : e->path, a.x + 190, rowy, a.w - 204, TH_CELL_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
        }
        if (!n) platform_draw_text_ex(win, tr("No requests yet"), -1, (Point){a.x + 14, a.y + 36}, TH_TEXT_FAINT, TH_FONT_UI, FONT_UI);
        // motore
        Rect e = { x + colw + 16, by, w - colw - 16, bh };
        ui_round_box(win, e, TH_SURFACE, TH_BORDER, 8);
        platform_draw_text_ex(win, tr("ENGINE"), -1, (Point){e.x + 14, e.y + 12}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        if (p->have_es) {
            char rows[8][2][64];
            int nr = 0;
            char t1[32], t2[32];
            fmt_bytes((double)p->es.db_pages * p->es.page_size, t1, sizeof(t1));
            snprintf(rows[nr][0], 64, "%s", tr("Data file")); snprintf(rows[nr++][1], 64, "%s (%lld pages)", t1, p->es.db_pages);
            snprintf(rows[nr][0], 64, "%s", tr("Page cache")); snprintf(rows[nr++][1], 64, tr("%d of %d pages used"), p->es.pool_used, p->es.pool_frames);
            snprintf(rows[nr][0], 64, "%s", tr("Disk reads")); snprintf(rows[nr++][1], 64, tr("%llu pages (%llu evicted)"), p->es.pool_misses, p->es.pool_evictions);
            fmt_bytes((double)p->es.wal_bytes, t2, sizeof(t2));
            snprintf(rows[nr][0], 64, "%s", tr("Write-ahead log")); snprintf(rows[nr++][1], 64, "%s, %llu checkpoints", t2, p->es.checkpoints);
            snprintf(rows[nr][0], 64, "%s", tr("Databases")); snprintf(rows[nr++][1], 64, tr("%d (%d tables)"), p->es.databases, p->es.tables);
            snprintf(rows[nr][0], 64, "%s", tr("Transaction")); snprintf(rows[nr++][1], 64, "%s", p->es.in_transaction ? "open" : "none");
            int ry = e.y + 34;
            for (int i = 0; i < nr && ry + 20 <= e.y + e.h - 6; i++, ry += 22) {
                platform_draw_text_ex(win, rows[i][0], -1, (Point){e.x + 14, ry}, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
                ui_text_clipped(win, rows[i][1], e.x + 140, ry, e.w - 154, TH_TEXT, TH_FONT_SMALL + 1, FONT_UI);
            }
            // barra della cache
            if (ry + 14 <= e.y + e.h - 6) {
                Rect bar = { e.x + 14, ry + 4, e.w - 28, 6 };
                platform_fill_rect_rounded(win, bar, TH_ELEVATED, 3);
                int fw = (int)(bar.w * hit / 100.0);
                if (fw > 0) platform_fill_rect_rounded(win, (Rect){bar.x, bar.y, fw, bar.h}, TH_SUCCESS, 3);
            }
        }
    }

    // tooltip sul secondo sotto il mouse
    int hi = chart_hover(p, p->chart_req), hl = chart_hover(p, p->chart_lat);
    if (hi >= 0 || hl >= 0) {
        int i = hi >= 0 ? hi : hl;
        Rect pr = hi >= 0 ? p->chart_req : p->chart_lat;
        const SvBucket* b = &p->series[i];
        int cx = pr.x + (int)((i + 0.5f) * bw);
        platform_fill_rect(win, (Rect){cx, pr.y, 1, pr.h}, ui_alpha(TH_TEXT_DIM, 120));
        char l1[64], l2[96];
        snprintf(l1, sizeof(l1), tr("%d s ago"), MON_SECS - 1 - i);
        if (b->requests) snprintf(l2, sizeof(l2), tr("%d req \xc2\xb7 %d err \xc2\xb7 avg %.1f ms \xc2\xb7 max %.1f ms"),
                                  b->requests, b->errors, b->total_ms / b->requests, b->max_ms);
        else snprintf(l2, sizeof(l2), tr("no requests"));
        tooltip(win, p->mx, p->my, l1, l2, (Rect){x0, top, cw, bottom - top});
    }
}

static const char* const LOG_FILTERS[6] = { "All", "Web", "PHP", "API", "MySQL", "Mail" };

static bool log_match(const ServerPanel* p, const SvLogEntry* e) {
    if (p->site_filter[0] && strcmp(e->site, p->site_filter)) return false;
    switch (p->log_filter) {
    case 1: return !strcmp(e->svc, "web") || !strcmp(e->svc, "proxy") || !e->svc[0];
    case 2: return !strcmp(e->svc, "php");
    case 3: return !strcmp(e->svc, "api");
    case 4: return !strcmp(e->svc, "mysql");
    case 5: return !strcmp(e->svc, "mail");
    default: return true;
    }
}

static void draw_requests(ServerPanel* p, int SW, int W, int H) {
    PlatformWindow* win = p->win;
    bool running = p->srv != NULL;
    int x0 = SW, cw = W - SW, top = p->top + SP_TOOLBAR_H, bottom = H - SP_FOOTER_H;
    platform_fill_rect(win, (Rect){x0, top, cw, bottom - top}, TH_EDITOR_BG);

    // intestazione (come RESULTS)
    Rect st = { x0, top, cw, SP_HEADER_H };
    platform_fill_rect(win, st, TH_SURFACE);
    platform_fill_rect(win, (Rect){x0, st.y + st.h - 1, cw, 1}, TH_BORDER);
    int hx = draw_tabs(p, x0, st);
    Color dot = running ? (p->stats.errors ? TH_WARNING : TH_SUCCESS) : TH_TEXT_FAINT;
    ui_circle(win, hx + 4, st.y + st.h / 2, 4, dot);
    char msg[200], up[32];
    if (running) {
        format_uptime(p->stats.uptime_s, up, sizeof(up));
        snprintf(msg, sizeof(msg), tr("%lld request%s \xc2\xb7 %lld error%s \xc2\xb7 %lld rows sent \xc2\xb7 %d open \xc2\xb7 up %s"),
                 p->stats.requests, p->stats.requests == 1 ? "" : "s", p->stats.errors, p->stats.errors == 1 ? "" : "s",
                 p->stats.rows_sent, p->stats.connections, up);
    } else snprintf(msg, sizeof(msg), "%s", tr("Server stopped"));
    int clw = link_w(p, "Clear");
    int shown = 0;
    for (int i = 0; i < p->nlog; i++) if (p->log[i].seq > p->log_cleared && log_match(p, &p->log[i])) shown++;
    int right = x0 + cw - 12;
    for (int f = 0; f < 6; f++) p->hit[HIT_LF0 + f] = (Rect){0, 0, 0, 0};
    if (p->tab == 0) {
        link_btn(p, HIT_CLEAR_LOG, (Rect){right - clw, st.y + 7, clw, st.h - 14}, "Clear", shown > 0);
        right -= clw + 10;
        // filtro per servizio, da destra a sinistra (se c'è spazio)
        for (int f = 5; f >= 0; f--) {
            int fw = platform_measure_text_ex(win, LOG_FILTERS[f], -1, TH_FONT_SMALL + 1, FONT_UI) + 16;
            if (right - fw < hx + 260) break;
            Rect r = { right - fw, st.y + 8, fw, st.h - 16 };
            p->hit[HIT_LF0 + f] = r;
            bool on = p->log_filter == f, hov = in_rect(r, p->mx, p->my);
            if (on || hov) platform_fill_rect_rounded(win, r, on ? TH_ACCENT_SOFT : TH_HOVER, 5);
            platform_draw_text_ex(win, LOG_FILTERS[f], -1, (Point){r.x + 8, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI)},
                                  on ? TH_ACCENT_TEXT : TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
            right = r.x - 2;
        }
        right -= 8;
    }
    if (p->tab == 0 && p->site_filter[0]) {             // filtro del sito (dalla scheda Sites): clic per toglierlo
        char fl[96];
        snprintf(fl, sizeof(fl), "%s.localhost  \xc3\x97", p->site_filter);
        int fw = platform_measure_text_ex(win, fl, -1, TH_FONT_SMALL + 1, FONT_UI_BOLD) + 18;
        Rect r = { hx + 14, st.y + 8, fw, st.h - 16 };
        p->hit[HIT_CLEAR_SITE] = r;
        platform_fill_rect_rounded(win, r, in_rect(r, p->mx, p->my) ? TH_HOVER : TH_ACCENT_SOFT, 5);
        platform_draw_text_ex(win, fl, -1, (Point){r.x + 9, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI_BOLD)}, TH_ACCENT_TEXT, TH_FONT_SMALL + 1, FONT_UI_BOLD);
        hx += fw + 8;
    }
    ui_text_clipped(win, msg, hx + 16, ui_text_y(win, st, TH_FONT_UI, FONT_UI), right - (hx + 16),
                    TH_TEXT, TH_FONT_UI, FONT_UI);

    if (p->tab == 1) { draw_monitor(p, x0, cw, top + SP_HEADER_H, bottom); return; }
    if (p->tab == 2) {
        p->sites_area = (Rect){x0, top + SP_HEADER_H, cw, bottom - top - SP_HEADER_H};
        sites_view_draw(p->sites_view, p->sites_area);
        return;
    }

    // griglia del registro
    static const char* const COLS[8] = { "time", "service", "client", "method", "path / query", "status", "ms", "sql / message" };
    int widths[7] = { 78, 64, 118, 66, 220, 60, 64 };
    if (cw < 900) { widths[2] = 0; widths[4] = 170; }
    if (cw < 640) { widths[3] = 0; widths[6] = 0; widths[1] = 0; }
    int cx[9];
    cx[0] = x0 + 16;
    for (int i = 0; i < 7; i++) cx[i + 1] = cx[i] + widths[i];
    cx[8] = x0 + cw - 12;
    Rect gh = { x0, top + SP_HEADER_H, cw, 30 };
    platform_fill_rect(win, gh, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){x0, gh.y + gh.h - 1, cw, 1}, TH_BORDER);
    for (int i = 0; i < 8; i++) {
        if (cx[i + 1] - cx[i] <= 0) continue;
        platform_draw_text_ex(win, COLS[i], -1, (Point){cx[i], ui_text_y(win, gh, TH_FONT_SMALL + 1, FONT_UI_BOLD)},
                              TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI_BOLD);
    }
    int ry = gh.y + gh.h;
    p->log_rect = (Rect){x0, ry, cw, bottom - ry};
    int visible = SV_MAX(1, p->log_rect.h / SP_ROW_H);
    p->log_scroll = SV_CLAMP(p->log_scroll, 0, SV_MAX(0, shown - visible));

    if (!shown) {                                       // stato vuoto (come "No results yet")
        int ccx = x0 + cw / 2, ccy = ry + (bottom - ry) / 2 - 30;
        ui_icon_table(win, ccx, ccy, 34, TH_TEXT_FAINT);
        const char* title = running ? "No requests yet" : "Server stopped";
        const char* detail = running ? "Call the address from an app, or copy the curl command on the left"
                                     : "Press F5 or Start server to accept requests from web and desktop apps";
        int tw = platform_measure_text_ex(win, title, -1, TH_FONT_UI + 2, FONT_UI_BOLD);
        platform_draw_text_ex(win, title, -1, (Point){ccx - tw / 2, ccy + 36}, TH_TEXT_MUTED, TH_FONT_UI + 2, FONT_UI_BOLD);
        int dw = platform_measure_text_ex(win, detail, -1, TH_FONT_UI, FONT_UI);
        ui_text_clipped(win, detail, SV_MAX(x0 + 16, ccx - dw / 2), ccy + 62, cw - 32, TH_TEXT_DIM, TH_FONT_UI, FONT_UI);
        return;
    }
    platform_set_clip(win, p->log_rect);
    int row = 0;
    for (int i = 0; i < p->nlog; i++) {
        const SvLogEntry* e = &p->log[i];
        if (e->seq <= p->log_cleared || !log_match(p, e)) continue;
        if (row++ < p->log_scroll) continue;
        int yy = ry + (row - 1 - p->log_scroll) * SP_ROW_H;
        if (yy > bottom) break;
        Rect rr = { x0, yy, cw, SP_ROW_H };
        if ((row & 1) == 0) platform_fill_rect(win, rr, TH_ROW_ODD);
        platform_fill_rect(win, (Rect){x0, yy + SP_ROW_H - 1, cw, 1}, ui_alpha(TH_BORDER, 120));
        int ty = ui_text_y(win, rr, TH_FONT_SMALL + 1, FONT_MONO);
        char ms[24], status[8];
        snprintf(ms, sizeof(ms), "%.1f", e->ms);
        snprintf(status, sizeof(status), "%d", e->status);
        Color sc = e->status >= 500 ? TH_ERROR_TEXT : e->status >= 400 ? TH_WARNING : TH_SUCCESS;
        char who[120];
        if (e->user[0]) snprintf(who, sizeof(who), "%.60s@%.48s", e->user, e->client);
        else snprintf(who, sizeof(who), "%.48s", e->client);
        const char* vals[8] = { e->when, e->svc[0] ? e->svc : "web", who, e->method, e->path, status, ms, e->detail };
        for (int k = 0; k < 8; k++) {
            int cwk = cx[k + 1] - cx[k] - 10;
            if (cwk <= 0) continue;
            Color c = k == 5 ? sc : k == 7 ? (e->status >= 400 ? TH_ERROR_TEXT : TH_CELL_TEXT) : k == 0 || k == 1 ? TH_TEXT_DIM : TH_CELL_TEXT;
            ui_text_clipped(win, vals[k], cx[k], ty, cwk, c, TH_FONT_SMALL + 1, FONT_MONO);
        }
    }
    platform_reset_clip(win);
}

static void draw_footer(ServerPanel* p, int W, int H) {
    PlatformWindow* win = p->win;
    Rect f = { 0, H - SP_FOOTER_H, W, SP_FOOTER_H };
    platform_fill_rect(win, f, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){0, f.y, W, 1}, TH_BORDER);
    int fs = TH_FONT_SMALL + 1, ty = ui_text_y(win, f, fs, FONT_UI), cy = f.y + SP_FOOTER_H / 2;
    bool running = p->srv != NULL;
    const char* help = "F5 Start / Stop";
    int hw = platform_measure_text_ex(win, help, -1, fs, FONT_UI_BOLD);
    platform_draw_text_ex(win, help, -1, (Point){W - 16 - hw, ty}, TH_ACCENT_TEXT, fs, FONT_UI_BOLD);
    char buf[200];
    snprintf(buf, sizeof(buf), "%s engine %s", SV_NAME, SV_VERSION_STR);
    int x = 16;
    ui_circle(win, x + 3, cy, 3, running ? TH_SUCCESS : TH_TEXT_FAINT);
    x += 12;
    x += platform_draw_text_ex(win, buf, -1, (Point){x, ty}, TH_TEXT_DIM, fs, FONT_UI) + 18;
    snprintf(buf, sizeof(buf), tr("API server %s"), tr(running ? "running" : "stopped"));
    x += platform_draw_text_ex(win, buf, -1, (Point){x, ty}, running ? TH_TEXT_MUTED : TH_TEXT_DIM, fs, FONT_UI) + 18;
    snprintf(buf, sizeof(buf), "%s%s%s", tr(g_settings.server_lan ? tr("local network") : tr("this computer only")),
             token_required() ? tr(" \xc2\xb7 token required") : "", g_settings.server_cors ? tr(" \xc2\xb7 CORS any origin") : "");
    ui_text_clipped(win, buf, x, ty, W - 16 - hw - 18 - x, TH_TEXT_DIM, fs, FONT_UI);
}

void server_panel_draw(ServerPanel* p, int W, int H) {
    if (!p) return;
    memset(p->hit, 0, sizeof(p->hit));
    platform_clear(p->win, TH_BG);
    int SW = p->side_cur = sidebar_width(p, W);
    p->side_max = SV_MAX(SP_SIDEBAR_MIN, W - 360);
    draw_requests(p, SW, W, H);
    draw_sidebar(p, SW, H);
    draw_toolbar(p, W);
    draw_footer(p, W, H);
    draw_toolbar_tip(p, W, H);
    if (p->tab == 2) sites_view_draw_overlay(p->sites_view, W, H);   // menu e procedura sopra tutto
}

// ── eventi ──────────────────────────────────────────────────────

static void copy_text(ServerPanel* p, int id, const char* text) {
    platform_set_clipboard(p->win, text);
    snprintf(p->flash, sizeof(p->flash), "%s", tr("Copied"));
    p->flash_hit = id;
    p->flash_until = platform_time_ms() + 1200;
}

// pagine di amministrazione nel browser: ogni volta un link monouso nuovo (entra e lascia il cookie di sessione); se il
// browser non si apre, il link negli appunti
static void open_admin(ServerPanel* p, int hit, const char* next) {
    if (!p->srv && !server_panel_start(p)) return;      // a server fermo prima lo avvia (come Open dei siti); se non parte, il motivo resta a sinistra
    char link[400];
    const char* u = sv_server_admin_link(p->srv, next, link, sizeof(link)) ? link : next ? p->mail_url : p->dash_url;
    if (!platform_open_url(u)) copy_text(p, hit, u);
}

static void commit_port(ServerPanel* p) {
    if (!p->port_edit) return;
    line_edit_focus(p->port_edit, false);
    char* end;
    long v = strtol(p->port_edit->text, &end, 10);
    if (end != p->port_edit->text && !*end && v >= 1024 && v <= 65535 && v != g_settings.server_port) {
        g_settings.server_port = (int)v;
        config_changed(p);
    }
}

static void web_commit(ServerPanel* p) {
    LineEdit* we = p->web_edit;
    if (!we) return;
    line_edit_focus(we, false);
    char v[1024];
    snprintf(v, sizeof(v), "%s", we->text);
    size_t n = strlen(v);
    while (n > 1 && (v[n - 1] == '/' || v[n - 1] == '\\' || v[n - 1] == ' ')) v[--n] = '\0';
    if (!strcmp(v, p->web_dir)) return;
    snprintf(p->web_dir, sizeof(p->web_dir), "%s", v);
    line_edit_set_text(we, v);
    web_save(p);
    if (p->srv) { server_panel_stop(p); server_panel_start(p); }
    else p->error[0] = '\0';
}

static void toggle(ServerPanel* p) {
    if (p->srv) server_panel_stop(p);
    else server_panel_start(p);
}

// azione della scheda dei siti
static ViewAction sites_action(ServerPanel* p, const SitesAction* a) {
    switch (a->kind) {
    case SA_OPEN_URL: {
        char m[900];
        if (!p->srv && !server_panel_start(p)) {         // Open a server fermo: prima lo avvia; se non parte, niente browser
            snprintf(m, sizeof(m), tr("The server did not start: %.700s"), p->error[0] ? p->error : tr("see the left column"));
            sites_view_status(p->sites_view, m, true);
            return VIEW_REDRAW;
        }
        if (!platform_open_url(a->arg)) {
            platform_set_clipboard(p->win, a->arg);
            snprintf(m, sizeof(m), tr("No browser could be opened: the address %.300s is in the clipboard"), a->arg);
            sites_view_status(p->sites_view, m, true);
        } else sites_view_status(p->sites_view, "", false);
        return VIEW_REDRAW;
    }
    case SA_OPEN_LINK: {                                 // pagina esterna (download): il server non serve
        if (!platform_open_url(a->arg)) {
            char m[900];
            platform_set_clipboard(p->win, a->arg);
            snprintf(m, sizeof(m), tr("No browser could be opened: the address %.300s is in the clipboard"), a->arg);
            sites_view_status(p->sites_view, m, true);
        }
        return VIEW_REDRAW;
    }
    case SA_OPEN_FOLDER: platform_open_folder(a->arg); return VIEW_REDRAW;
    case SA_SHOW_REQUESTS:
        snprintf(p->site_filter, sizeof(p->site_filter), "%.63s", a->arg);
        p->tab = 0;
        p->log_scroll = 0;
        return VIEW_REDRAW;
    case SA_SHARE: share_open(p, a->arg); return VIEW_REDRAW;
    case SA_COPY: platform_set_clipboard(p->win, a->arg); return VIEW_REDRAW;
    case SA_APPLY: return VIEW_SITES_APPLY;
    case SA_REDRAW: return VIEW_REDRAW;
    default: return VIEW_NONE;
    }
}

// un controllo del pannello (o la stessa voce dalla barra dei menu)
static ViewAction hit_action(ServerPanel* p, int hit) {
    LineEdit* we = p->web_edit;
    char ex[400];
    if (hit >= HIT_GROUP0 && hit <= HIT_GROUP_LAST) { p->side_closed ^= 1u << (hit - HIT_GROUP0); return VIEW_REDRAW; }
    switch (hit) {
        case HIT_COPY_URL: copy_text(p, hit, p->url); break;
        case HIT_COPY_LAN: copy_text(p, hit, p->lan_url); break;
        case HIT_USE_PORT:                              // P4.22: la porta proposta diventa quella delle impostazioni
            if (p->fix_setting && p->fix_port) {
                *p->fix_setting = p->fix_port;
                if (p->fix_enable) *p->fix_enable = 1;
                p->fix_port = 0;
                p->fix_setting = p->fix_enable = NULL;
                p->error[0] = '\0';
                save_settings(p);
                if (p->srv) server_panel_stop(p);
                server_panel_start(p);
            }
            break;
        case HIT_STOP_OTHER:                            // P4.22: l'altro SegVault si chiude, la porta resta questa
            if (p->fix_pid) {
                char e[300];
                bool ok = sv_stop_segvault(p->fix_pid, 10000, e, sizeof(e));
                if (!ok) { snprintf(p->error, sizeof(p->error), "%s", e); p->fix_pid = 0; break; }
                if (p->fix_enable) *p->fix_enable = 1;
                p->fix_port = p->fix_pid = 0;
                p->fix_setting = p->fix_enable = NULL;
                p->error[0] = '\0';
                save_settings(p);
                if (p->srv) server_panel_stop(p);
                server_panel_start(p);
            }
            break;
        case HIT_PORT_MINUS: case HIT_PORT_PLUS:
            g_settings.server_port = SV_CLAMP(g_settings.server_port + (hit == HIT_PORT_PLUS ? 1 : -1), 1024, 65535);
            config_changed(p);
            break;
        case HIT_ACCESS_LOCAL: case HIT_ACCESS_LAN:
            if (g_settings.server_lan != (hit == HIT_ACCESS_LAN)) { g_settings.server_lan = hit == HIT_ACCESS_LAN; config_changed(p); }
            break;
        case HIT_TOKEN_OFF: case HIT_TOKEN_ON:
            if (g_settings.server_token != (hit == HIT_TOKEN_ON)) { g_settings.server_token = hit == HIT_TOKEN_ON; config_changed(p); }
            break;
        case HIT_LF0: case HIT_LF1: case HIT_LF2: case HIT_LF3: case HIT_LF4: case HIT_LF5:
            p->log_filter = hit - HIT_LF0;
            p->log_scroll = 0;
            break;
        case HIT_TAB_REQ: case HIT_TAB_MON: case HIT_TAB_SITES:
            p->tab = hit == HIT_TAB_MON ? 1 : hit == HIT_TAB_SITES ? 2 : 0;
            p->last_mon = 0;
            if (p->tab == 2) sites_reload(p);
            break;
        case HIT_CLEAR_SITE:
            p->site_filter[0] = '\0';
            p->log_scroll = 0;
            break;
        case HIT_USERS_OFF: case HIT_USERS_ON:
            if (g_settings.server_users != (hit == HIT_USERS_ON)) { g_settings.server_users = hit == HIT_USERS_ON; config_changed(p); }
            break;
        case HIT_MYSQL_OFF: case HIT_MYSQL_ON:
            service_switch(p, &g_settings.server_mysql, hit == HIT_MYSQL_ON, SV_SVC_MYSQL);
            break;
        case HIT_COPY_MYSQL: copy_text(p, hit, p->mysql_addr); break;
        case HIT_PHP_OFF: case HIT_PHP_ON:
            service_switch(p, &g_settings.server_php, hit == HIT_PHP_ON, SV_SVC_PHP);
            break;
        case HIT_COPY_TOKEN: copy_text(p, hit, p->token); break;
        case HIT_COPY_ROOTPW: copy_text(p, hit, p->root_pw); break;
        case HIT_NEW_TOKEN:
            token_load(p, true);                        // le app con il token vecchio ricevono 401
            config_changed(p);
            snprintf(p->flash, sizeof(p->flash), "%s", tr("Done"));
            p->flash_hit = hit;
            p->flash_until = platform_time_ms() + 1200;
            break;
        case HIT_CORS_OFF: case HIT_CORS_ON:
            if (g_settings.server_cors != (hit == HIT_CORS_ON)) { g_settings.server_cors = hit == HIT_CORS_ON; config_changed(p); }
            break;
        case HIT_TIME_MINUS: case HIT_TIME_PLUS: {
            static const int STEPS[] = { 0, 5, 10, 30, 60, 120, 300, 600 };
            int n = (int)(sizeof(STEPS) / sizeof(STEPS[0])), k = 0;
            while (k < n - 1 && STEPS[k] < g_settings.server_timeout) k++;
            k = SV_CLAMP(k + (hit == HIT_TIME_PLUS ? 1 : -1), 0, n - 1);
            g_settings.server_timeout = STEPS[k];
            config_changed(p);
            break;
        }
        case HIT_COPY_EXAMPLE: example_text(p, ex, sizeof(ex), false); copy_text(p, hit, ex); break;
        case HIT_CLEAR_LOG: p->log_cleared = p->nlog ? p->log[0].seq : 0; p->log_scroll = 0; break;
        case HIT_OPEN_SITE:
            if (!platform_open_url(p->site_url)) copy_text(p, hit, p->site_url);
            break;
        case HIT_OPEN_MAIL: open_admin(p, hit, "/.segvault/mail/"); break;
        case HIT_MAIL0: case HIT_MAIL0 + 1: case HIT_MAIL0 + 2: case HIT_MAIL0 + 3: case HIT_MAIL_LAST: {
            char nx[64];
            snprintf(nx, sizeof(nx), "/.segvault/mail/?id=%ld", p->mail_last[hit - HIT_MAIL0].id);
            open_admin(p, hit, nx);
            break;
        }
        case HIT_OPEN_DASH: open_admin(p, hit, NULL); break;
        case HIT_EDIT_PHPINI: {
            // php.ini del php-cgi in uso (creato da php.ini-development se manca); vale dal prossimo avvio
            char php[1024] = "", ini[1200];
            if (p->php_cgi[0]) snprintf(php, sizeof(php), "%s", p->php_cgi);
            else if (!fcgi_find_php_cgi(php, sizeof(php))) { snprintf(p->error, sizeof(p->error), tr("php-cgi not found")); break; }
            if (!fcgi_php_ini(php, true, ini, sizeof(ini)) || !platform_open_file(ini)) {
                snprintf(p->error, sizeof(p->error), tr("Cannot open %.200s"), ini);
                break;
            }
            snprintf(p->flash, sizeof(p->flash), "%s", tr("Restart the server after saving"));
            break;
        }
        case HIT_AUTO_OFF: case HIT_AUTO_ON: {
            // riga di comando: questo eseguibile, --server --tray, la cartella dati in forma assoluta
            char exe[1024] = "", data[1024] = "", cmd[2300];
#ifdef _WIN32
            DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
            if (n == 0 || n >= sizeof(exe)) exe[0] = '\0';
            if (!_fullpath(data, p->data_dir[0] ? p->data_dir : ".", sizeof(data))) data[0] = '\0';
#else
            ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
            exe[n > 0 ? n : 0] = '\0';
            if (!realpath(p->data_dir[0] ? p->data_dir : ".", data)) data[0] = '\0';
#endif
            snprintf(cmd, sizeof(cmd), "\"%s\" --server --tray \"%s\"", exe, data);
            bool on = hit == HIT_AUTO_ON;
            if (!exe[0] || !data[0] || !platform_autostart_set(on, cmd))
                snprintf(p->error, sizeof(p->error), "%s", tr("Cannot change the start at login setting"));
            break;
        }
        case HIT_HTTPS_OFF: case HIT_HTTPS_ON:
            service_switch(p, &g_settings.server_https, hit == HIT_HTTPS_ON, SV_SVC_HTTPS);
            break;
        case HIT_OPEN_HTTPS:
            if (!platform_open_url(p->https_url)) copy_text(p, hit, p->https_url);
            break;
        case HIT_TRUST_CA: {
            char cd[600], out[4000];
            snprintf(cd, sizeof(cd), "%s%scerts", p->data_dir, p->data_dir[0] ? "/" : "");
            int r = tls_trust_ca(cd, out, sizeof(out));
            // in una riga: le righe dopo la prima dicono dove è stata aggiunta
            char* nl = strchr(out, '\n');
            const char* rest = nl ? nl + 1 : out;
            snprintf(p->trust_msg, sizeof(p->trust_msg), "%s%.380s", r == 0 ? "Trusted. " : "", rest);
            for (char* q = p->trust_msg; *q; q++) if (*q == '\n') *q = ' ';
            break;
        }
        case HIT_MAIL_OFF: case HIT_MAIL_ON:
            service_switch(p, &g_settings.server_mail, hit == HIT_MAIL_ON, SV_SVC_MAIL);
            break;
        case HIT_BROWSE_WEB:
            folder_pick_start(p->win, we, tr("Choose the web folder"));
            break;
        case HIT_CLEAR_WEB:
            if (we) line_edit_set_text(we, "");
            web_commit(p);
            break;
        default: return VIEW_NONE;
    }
    return VIEW_REDRAW;
}

ViewAction server_panel_event(ServerPanel* p, sEvent* evt) {
    if (!p) return VIEW_NONE;
    // bordo della sidebar: si trascina per allargarla (come quello dell'editor)
    if (p->side_drag) {
        if (evt->type == EVT_MOUSE_MOVE) { p->side_w = SV_CLAMP(evt->mouse_x, SP_SIDEBAR_MIN, SV_MAX(SP_SIDEBAR_MIN, p->side_max)); platform_set_cursor(p->win, CURSOR_RESIZE_H); }
        else if (evt->type == EVT_MOUSE_UP) p->side_drag = false;
        if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_UP) return VIEW_REDRAW;
    }
    bool site_modal = p->tab == 2 && p->sites_view && sites_view_modal(p->sites_view);
    if ((evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN) && !site_modal) {
        Rect sv = p->side_view;
        // fascia di 12 px: poca dentro (lì c'è la barra di scorrimento), il resto sul margine del registro
        int dx = evt->mouse_x - p->side_cur;
        bool edge = dx >= -3 && dx <= 8 && evt->mouse_y >= sv.y - SP_HEADER_H && evt->mouse_y < sv.y + sv.h;
        bool changed = edge != p->side_hover;
        if (changed) platform_set_cursor(p->win, edge ? CURSOR_RESIZE_H : CURSOR_ARROW);
        p->side_hover = edge;
        if (edge && evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT) { p->side_drag = true; return VIEW_REDRAW; }
        if (changed && evt->type == EVT_MOUSE_MOVE) return VIEW_REDRAW;
    }
    if (p->tab == 2 && p->sites_view) {                  // scheda dei siti: procedura e menu prendono tutto
        bool modal = sites_view_modal(p->sites_view);
        bool mouse = evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_UP || evt->type == EVT_MOUSE_WHEEL;
        bool inside = mouse && in_rect(p->sites_area, evt->mouse_x, evt->mouse_y);
        if (modal || inside || evt->type == EVT_MOUSE_MOVE) {
            SitesAction a = sites_view_event(p->sites_view, evt);
            ViewAction r = sites_action(p, &a);
            if (modal || inside) return r;
        }
    }
    LineEdit* pe = p->port_edit;
    Widget* btns[3] = { (Widget*)p->btn_toggle, (Widget*)p->btn_copy, (Widget*)p->btn_admin };

    // pulsanti della toolbar (stesso widget dell'editor: hover, pressione, click al rilascio)
    if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_UP) {
        p->pending = ACT_NONE;
        for (int i = 0; i < 3; i++) if (btns[i]) widget_handle_event(btns[i], evt);
        int act = p->pending;
        p->pending = ACT_NONE;
        if (act == ACT_TOGGLE) { toggle(p); return VIEW_REDRAW; }
        if (act == ACT_COPY && p->srv) { copy_text(p, HIT_COPY_URL, p->url); return VIEW_REDRAW; }
        if (act == ACT_ADMIN) { open_admin(p, HIT_OPEN_DASH, NULL); return VIEW_REDRAW; }
    }
    if (evt->type == EVT_MOUSE_MOVE) {
        p->mx = evt->mouse_x; p->my = evt->mouse_y;
        if (pe) widget_handle_event((Widget*)pe, evt);
        if (p->web_edit) widget_handle_event((Widget*)p->web_edit, evt);
        return VIEW_REDRAW;
    }
    if (evt->type == EVT_MOUSE_WHEEL) {
        if (in_rect(p->log_rect, evt->mouse_x, evt->mouse_y)) { p->log_scroll -= evt->wheel_delta * 3; if (p->log_scroll < 0) p->log_scroll = 0; }
        else if (in_rect(p->side_view, evt->mouse_x, evt->mouse_y)) {
            p->side_scroll = SV_CLAMP(p->side_scroll - evt->wheel_delta * 48, 0, SV_MAX(0, p->side_content - p->side_view.h));
        }
        return VIEW_REDRAW;
    }
    // cartella web: Invio conferma (e riavvia il server), Esc annulla
    LineEdit* we = p->web_edit;
    if (we && line_edit_focused(we) && (evt->type == EVT_KEY_DOWN || evt->type == EVT_CHAR)) {
        if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ENTER) { web_commit(p); return VIEW_REDRAW; }
        if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) { line_edit_set_text(we, p->web_dir); line_edit_focus(we, false); return VIEW_REDRAW; }
        widget_handle_event((Widget*)we, evt);
        return VIEW_REDRAW;
    }
    // campo della porta: tastiera mentre ha il focus, Invio conferma, Esc annulla
    if (pe && line_edit_focused(pe) && (evt->type == EVT_KEY_DOWN || evt->type == EVT_CHAR)) {
        if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ENTER) { commit_port(p); return VIEW_REDRAW; }
        if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) { line_edit_focus(pe, false); return VIEW_REDRAW; }
        if (evt->type == EVT_CHAR && (evt->character < '0' || evt->character > '9')) return VIEW_NONE;
        widget_handle_event((Widget*)pe, evt);
        return VIEW_REDRAW;
    }
    if (evt->type == EVT_MOUSE_UP) {
        if (pe) widget_handle_event((Widget*)pe, evt);
        if (p->web_edit) widget_handle_event((Widget*)p->web_edit, evt);
        return VIEW_REDRAW;
    }
    if (evt->type == EVT_KEY_DOWN) {
        if (evt->key == KEY_F5) { toggle(p); return VIEW_REDRAW; }
        if (evt->key == KEY_DOWN) { p->log_scroll++; return VIEW_REDRAW; }
        if (evt->key == KEY_UP && p->log_scroll > 0) { p->log_scroll--; return VIEW_REDRAW; }
        if (evt->key == KEY_PAGEDOWN) { p->log_scroll += 10; return VIEW_REDRAW; }
        if (evt->key == KEY_PAGEUP) { p->log_scroll = SV_MAX(0, p->log_scroll - 10); return VIEW_REDRAW; }
        if (evt->key == KEY_HOME) { p->log_scroll = 0; return VIEW_REDRAW; }
        return VIEW_NONE;
    }
    if (evt->type != EVT_MOUSE_DOWN || evt->mouse_button != SV_MOUSE_LEFT) return VIEW_NONE;

    int x = evt->mouse_x, y = evt->mouse_y;
    if (we) {
        if (we->base.visible && in_rect(we->base.bounds, x, y) && !side_hidden(p, x, y)) {
            if (pe && line_edit_focused(pe)) commit_port(p);
            if (!line_edit_focused(we)) line_edit_focus(we, true);
            widget_handle_event((Widget*)we, evt);
            return VIEW_REDRAW;
        }
        if (line_edit_focused(we)) web_commit(p);
    }
    if (pe) {
        if (pe->base.visible && in_rect(pe->base.bounds, x, y) && !side_hidden(p, x, y)) {
            if (!line_edit_focused(pe)) { line_edit_focus(pe, true); line_edit_select_all(pe); }
            else widget_handle_event((Widget*)pe, evt);
            return VIEW_REDRAW;
        }
        if (line_edit_focused(pe)) commit_port(p);
    }
    int hit = -1;
    for (int i = 0; i < HIT_COUNT && hit < 0; i++) if (in_rect(p->hit[i], x, y)) hit = i;
    if (hit >= 0 && hit != HIT_TAB_REQ && hit != HIT_TAB_MON && hit != HIT_TAB_SITES && hit != HIT_CLEAR_SITE && hit != HIT_CLEAR_LOG &&
        (hit < HIT_LF0 || hit > HIT_LF5) && side_hidden(p, x, y)) hit = -1;
    return hit_action(p, hit);
}

// ── barra dei menu ──────────────────────────────────────────────

void server_panel_set_top(ServerPanel* p, int top) { if (p) p->top = top; }

static void show_tab(ServerPanel* p, int tab) {
    if (p->tab == tab) return;
    p->tab = tab;
    p->last_mon = 0;
    if (tab == 2) sites_reload(p);
}

static void open_path(ServerPanel* p, const char* path, bool folder) {
    if (!path[0] || !(folder ? platform_open_folder(path) : platform_open_file(path)))
        snprintf(p->error, sizeof(p->error), tr("Cannot open %.200s"), path[0] ? path : "-");
}

ViewAction server_panel_command(ServerPanel* p, ServerCmd c) {
    if (!p) return VIEW_NONE;
    int checked;
    if (!server_panel_cmd_state(p, c, &checked)) return VIEW_NONE;
    switch (c) {
    case SC_TOGGLE:  toggle(p); return VIEW_REDRAW;
    case SC_RESTART: server_panel_stop(p); server_panel_start(p); return VIEW_REDRAW;
    case SC_COPY_URL:    return hit_action(p, HIT_COPY_URL);
    case SC_COPY_LAN:    return hit_action(p, HIT_COPY_LAN);
    case SC_COPY_MYSQL:  return hit_action(p, HIT_COPY_MYSQL);
    case SC_COPY_TOKEN:  return hit_action(p, HIT_COPY_TOKEN);
    case SC_COPY_ROOTPW: return hit_action(p, HIT_COPY_ROOTPW);
    case SC_OPEN_SITE:   return hit_action(p, HIT_OPEN_SITE);
    case SC_OPEN_HTTPS:  return hit_action(p, HIT_OPEN_HTTPS);
    case SC_OPEN_DASH:   return hit_action(p, HIT_OPEN_DASH);
    case SC_OPEN_MAIL:   return hit_action(p, HIT_OPEN_MAIL);
    case SC_EDIT_PHPINI: return hit_action(p, HIT_EDIT_PHPINI);
    case SC_TRUST_CA:    return hit_action(p, HIT_TRUST_CA);
    case SC_OPEN_WEB_DIR:  open_path(p, p->web_dir, true); return VIEW_REDRAW;
    case SC_OPEN_DATA_DIR: open_path(p, p->data_dir[0] ? p->data_dir : ".", true); return VIEW_REDRAW;
    case SC_OPEN_SERVER_INI: {
        char ini[1100];
        web_path(p, ini, sizeof(ini));
        FILE* f = fopen(ini, "a");                        // lo crea vuoto se manca: c'è sempre qualcosa da aprire
        if (f) fclose(f);
        open_path(p, ini, false);
        return VIEW_REDRAW;
    }
    case SC_OPEN_IN_EDITOR:
        if (!devtools_open_in_editor(p->web_dir)) snprintf(p->error, sizeof(p->error), "%s", tr("VS Code could not be started"));
        return VIEW_REDRAW;
    case SC_TAB_SITES: show_tab(p, 2); return VIEW_REDRAW;
    case SC_TAB_REQ:   show_tab(p, 0); return VIEW_REDRAW;
    case SC_TAB_MON:   show_tab(p, 1); return VIEW_REDRAW;
    case SC_LF_ALL: case SC_LF_WEB: case SC_LF_PHP: case SC_LF_API: case SC_LF_MYSQL: case SC_LF_MAIL:
        show_tab(p, 0);
        p->log_filter = (int)(c - SC_LF_ALL);
        p->log_scroll = 0;
        return VIEW_REDRAW;
    case SC_CLEAR_LOG: show_tab(p, 0); return hit_action(p, HIT_CLEAR_LOG);
    case SC_NEW_SITE: case SC_IMPORT: case SC_TOOLS: case SC_GET_PHP: case SC_RECHECK: {
        show_tab(p, 2);                                   // procedura e strumenti stanno nella scheda dei siti
        static const SitesCommand MAP[] = { SVC_NEW_SITE, SVC_IMPORT, SVC_TOOLS, SVC_GET_PHP, SVC_RECHECK };
        SitesAction a = sites_view_command(p->sites_view, MAP[c - SC_NEW_SITE]);
        return sites_action(p, &a);
    }
    default: return VIEW_NONE;
    }
}

bool server_panel_cmd_state(const ServerPanel* p, ServerCmd c, int* checked) {
    *checked = -1;
    if (!p) return false;
    bool run = p->srv != NULL;
    switch (c) {
    case SC_RESTART: case SC_COPY_URL: return run;
    case SC_OPEN_DASH:   return true;                     // a server fermo lo avvia
    case SC_COPY_LAN:    return run && p->lan_url[0];
    case SC_COPY_MYSQL:  return run && g_settings.server_mysql && p->mysql_addr[0];
    case SC_COPY_TOKEN:  return run && token_required() && p->token[0];
    case SC_COPY_ROOTPW: return p->root_pw[0] != '\0';
    case SC_OPEN_SITE:   return run && p->site_url[0];
    case SC_OPEN_HTTPS:  return run && g_settings.server_https && p->https_url[0];
    case SC_OPEN_MAIL:   return run && g_settings.server_mail;
    case SC_EDIT_PHPINI: return p->have_php || p->php_cgi[0];
    case SC_TRUST_CA:    return g_settings.server_https;
    case SC_OPEN_WEB_DIR: return p->web_dir[0] != '\0';
    case SC_OPEN_IN_EDITOR: return p->web_dir[0] && p->have_editor;
    case SC_TAB_SITES: *checked = p->tab == 2; return true;
    case SC_TAB_REQ:   *checked = p->tab == 0; return true;
    case SC_TAB_MON:   *checked = p->tab == 1; return true;
    case SC_LF_ALL: case SC_LF_WEB: case SC_LF_PHP: case SC_LF_API: case SC_LF_MYSQL: case SC_LF_MAIL:
        *checked = p->tab == 0 && p->log_filter == (int)(c - SC_LF_ALL);
        return true;
    case SC_CLEAR_LOG: return p->nlog > 0;
    case SC_NEW_SITE: case SC_IMPORT: case SC_TOOLS: case SC_GET_PHP: case SC_RECHECK: return p->sites_view != NULL;
    default: return true;
    }
}

void server_panel_context(const ServerPanel* p, char* out, size_t n) {
    if (!n) return;
    out[0] = 0;
    if (!p) return;
    size_t k = 0;
#define CTX_ADD(...) do { if (k < n) { int w_ = snprintf(out + k, n - k, __VA_ARGS__); if (w_ > 0) k += (size_t)w_; } } while (0)
    if (!p->srv) CTX_ADD("Server: stopped\n");
    else CTX_ADD("Server: running. HTTP port %d, HTTPS %d, MySQL %d, mail %d, Redis %d (0 = off)\n",
                 sv_server_port(p->srv), sv_server_https_port(p->srv), sv_server_mysql_port(p->srv),
                 sv_server_mail_port(p->srv), sv_server_redis_port(p->srv));
    if (p->error[0]) CTX_ADD("Last server error: %s\n", p->error);
    int shown = 0;
    for (int i = 0; i < p->nlog && shown < 10; i++) {
        const SvLogEntry* e = &p->log[i];
        if (e->status < 400) continue;
        if (!shown++) CTX_ADD("Recent failed requests:\n");
        CTX_ADD("%s %s %s %s -> %d %s\n", e->when, e->svc, e->method, e->path, e->status, e->detail);
    }
#undef CTX_ADD
    if (k >= n) out[n - 1] = 0;
}
