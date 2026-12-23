/*
SCOPO: scheda "Sites" e procedura "New site" del pannello Server (vedi sites_view.h).
*/
#include "../app/i18n.h"
#include "sites_view.h"
#include "folder_pick.h"
#include "theme.h"
#include "line_edit.h"
#include "../app/sites.h"
#include "../app/migrate.h"
#include "../app/sql_import.h"
#include "../bridge/db_api.h"
#include "../app/devtools.h"
#include "../server/server.h"
#include "../server/fastcgi.h"
#include "../server/procs.h"
#include "../../include/common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>   // ShellExecuteExA "runas" (U5)
#else
#include <unistd.h>     // readlink
#endif

#define CARD_W   300
#define CARD_H   156
#define GAP      16
#define PAD      20
#define MAX_PHP  8

enum { PEND_NONE, PEND_CREATE, PEND_SET_PHP, PEND_REMOVE, PEND_IMPORT, PEND_PROBE, PEND_GET_PHP, PEND_HOSTS };
enum { MENU_NONE, MENU_PHP, MENU_MORE };
enum { MI_COPY_URL = 100, MI_COPY_PW, MI_EDITOR, MI_SHARE, MI_HOSTS, MI_REMOVE, MI_PHP_DEFAULT = 200 };   // voci dei menu (PHP: MI_PHP_DEFAULT + i + 1)

typedef struct { Rect card, open, https, folder, req, php, more, pub; } CardHit;

#define NTPL 10
static const char* const TPL_TITLE[NTPL] = { "Static site", "PHP app", "Existing folder", "Dev server", "WordPress", "Laravel", "Symfony", "Drupal", "Next.js", "SvelteKit" };
static const char* const TPL_TEXT[NTPL] = {
    "HTML, CSS and JavaScript files, served as they are",
    "An index.php to start from, with an optional database",
    "A project you already have, wherever it is",
    "Vite, Next.js, Django... running on a port of this computer",
    "The latest WordPress from wordpress.org, with its database",
    "composer create-project laravel/laravel, with its database",
    "composer create-project symfony/skeleton",
    "composer create-project drupal/recommended-project, with its database",
    "npx create-next-app, kept running by SegVault, with its database",
    "npx sv create (minimal, TypeScript), kept running, with its database" };

static bool tpl_node(int t) { return t == TPL_NEXTJS || t == TPL_SVELTEKIT; }
static bool tpl_web(int t) { return t == TPL_STATIC || t == TPL_PHP || t == TPL_WORDPRESS || t == TPL_LARAVEL || t == TPL_SYMFONY || t == TPL_DRUPAL || tpl_node(t); }   // nella cartella web
static bool tpl_php(int t) { return t == TPL_PHP || t == TPL_EXISTING || t == TPL_WORDPRESS || t == TPL_LARAVEL || t == TPL_SYMFONY || t == TPL_DRUPAL; }

struct SitesView {
    PlatformWindow* win;
    SiteInfo*  sites;
    int        n;
    CardHit*   hits;
    char       web_dir[1024], default_web[1024], ini_path[1100];
    int        port, https_port, mysql_port;
    bool       php_on, mysql_on, have_composer, have_npm;
    char       php[MAX_PHP][24];
    int        nphp;
    int        mx, my, scroll, content_h;
    Rect       area, new_card, empty_btn;
    char       status[300];
    bool       status_err;
    // menu
    int        menu, menu_site, menu_n;
    Rect       menu_rect, menu_item[MAX_PHP + 4];
    int        menu_id[MAX_PHP + 4];
    char       menu_label[MAX_PHP + 4][48];
    // procedura
    bool       wiz;
    int        step, tpl, php_sel;                 // php_sel: -1 predefinita, altrimenti indice in php[]
    bool       make_db;
    LineEdit*  le_name, *le_web, *le_folder, *le_port, *le_cmd;
    Rect       browse_web, browse_folder;               // "Browse…" accanto ai campi cartella
    Rect       wiz_panel, wiz_close, tpl_rect[NTPL], btn_back, btn_next, db_box, php_chip[MAX_PHP + 1];
    char       wiz_err[300];
    bool       done, done_ok;
    char       done_msg[400], done_url[200], done_folder[1100];
    Rect       done_open, done_folder_btn, done_close;
    // operazione in attesa (copiata dai widget: sites_view_apply gira in un altro thread)
    int        pend;
    SiteRequest req;
    char       p_name[64], p_web[1024], p_folder[1024], p_cmd[512], p_php[24], p_pw[64];
    SiteInfo   p_site;
    bool       p_hosts_add;                               // U5: NOME.test nel file hosts (false = toglierlo)
    SiteResult res;
    SitesApplied applied;
    // passaggio da XAMPP / Laragon / UniServerZ (P4.13)
    bool       mig_looked;
    char       mig_root[1024], php_cgi[1024];
    MigKind    mig_kind;
    Rect       import_btn;
    int        mig_added, mig_skipped, mig_php;   // mig_php: righe di php.ini cambiate (-1 = php-cgi non trovato)
    MigDbStats mig_db;                         // database copiati dal vecchio MySQL (P4.13)
    char       mig_dberr[256];                  // vuoto = copia riuscita
    // strumenti di sviluppo (P4.24): cosa c'è, dove prenderlo
    bool       have_php, have_editor;
    bool       tools, probed;
    bool       tfound[DT_COUNT];
    char       tver[DT_COUNT][32], tcmd[DT_COUNT][160];
    char       tools_msg[300];
    bool       tools_err;
    Rect       tools_btn, tools_panel, tools_close, tools_recheck, tools_done, t_link[DT_COUNT], t_cmd[DT_COUNT], t_get_php, t_add_php[3], x_link[3];
    char       get_ver[8];                                // la versione da scaricare in php\<v> ("" = PHP principale)
    Rect       php_banner_btn, done_link;
    char       share_site[64], share_url[200];    // U6: il sito sul tunnel pubblico e il suo indirizzo ("" finché non c'è)
    // cloudflared scaricato in un thread: la finestra resta usabile e il menu del sito lo annulla subito
    PlatformThread* cf_thread;
    atomic_int cf_cancel, cf_done;
    bool       cf_ok;
    char       cf_site[64], cf_err[400], cf_ready[64];   // cf_ready: scaricato, il tunnel di questo sito è da aprire
};

static void cf_worker(void* arg) {
    SitesView* v = arg;
    db_set_thread_cancel(&v->cf_cancel);                 // run_wait ferma curl appena si annulla
    v->cf_ok = devtools_get_cloudflared(v->cf_err, sizeof(v->cf_err));
    db_set_thread_cancel(NULL);
    atomic_store(&v->cf_done, 1);
}

// pagine utili anche se non sono strumenti da controllare
static const char* const X_NAME[3] = { "WordPress", "Laragon", "XAMPP" };
static const char* const X_URL[3] = { "https://wordpress.org/download/", "https://laragon.org/download/",
                                      "https://www.apachefriends.org/download.html" };

static bool in_rect(Rect r, int x, int y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void text_center(PlatformWindow* win, Rect r, const char* t, Color c, int size, FontStyle st) {
    int w = platform_measure_text_ex(win, t, -1, size, st);
    platform_draw_text_ex(win, t, -1, (Point){r.x + (r.w - w) / 2, ui_text_y(win, r, size, st)}, c, size, st);
}

// 0 = normale, 1 = primario, 2 = pericolo, 3 = solo testo (come i link del pannello)
static void button(SitesView* v, Rect r, const char* label, int kind) {
    PlatformWindow* win = v->win;
    bool hov = in_rect(r, v->mx, v->my);
    if (kind == 1) platform_fill_rect_rounded(win, r, hov ? TH_ACCENT_HOVER : TH_ACCENT, 6);
    else if (kind == 2) platform_fill_rect_rounded(win, r, hov ? ui_mix(TH_ERROR, TH_TEXT, 0.15f) : TH_ERROR, 6);
    else if (kind == 3) { if (hov) platform_fill_rect_rounded(win, r, TH_HOVER, 5); }
    else ui_round_box(win, r, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER, 6);
    FontStyle fs = kind == 1 || kind == 2 ? FONT_UI_BOLD : FONT_UI;
    int size = kind == 3 ? TH_FONT_SMALL + 1 : TH_FONT_UI;
    Color c = kind == 1 || kind == 2 ? TH_ON_ACCENT : kind == 3 ? (hov ? TH_TEXT : TH_TEXT_MUTED) : TH_TEXT;
    text_center(win, r, tr(label), c, size, fs);
}

// testo su più righe nella larghezza w: a capo sulle parole, o dove capita se una parola (un percorso) non ci sta;
// ritorna l'altezza usata
static int text_wrap(PlatformWindow* win, const char* t, int x, int y, int w, Color c, int size) {
    return ui_text_wrap(win, tr(t), x, y, w, c, size);
}

static int text_w(SitesView* v, const char* t, int size, FontStyle fs) { return platform_measure_text_ex(v->win, t, -1, size, fs); }

static LineEdit* mk(SitesView* v, const char* ph) {
    LineEdit* le = line_edit_create(ph);
    if (le) { le->win = v->win; le->base.visible = false; }
    return le;
}

SitesView* sites_view_create(PlatformWindow* win) {
    SitesView* v = calloc(1, sizeof(SitesView));
    if (!v) return NULL;
    v->win = win;
    v->le_name = mk(v, "my-site");
    v->le_web = mk(v, "web folder");
    v->le_folder = mk(v, "/path/to/the/project");
    v->le_port = mk(v, "5173");
    v->le_cmd = mk(v, "npm run dev (optional)");
    v->php_sel = -1;
    return v;
}

void sites_view_destroy(SitesView* v) {
    if (!v) return;
    if (v->cf_thread) { atomic_store(&v->cf_cancel, 1); platform_thread_join(v->cf_thread); }   // curl si ferma entro 50 ms
    LineEdit* all[5] = { v->le_name, v->le_web, v->le_folder, v->le_port, v->le_cmd };
    for (int i = 0; i < 5; i++) if (all[i]) widget_destroy((Widget*)all[i]);
    sites_free(v->sites);
    free(v->hits);
    free(v);
}

void sites_view_reload(SitesView* v, const SitesEnv* e) {
    if (!v || !e) return;
    snprintf(v->web_dir, sizeof(v->web_dir), "%s", e->web_dir ? e->web_dir : "");
    snprintf(v->default_web, sizeof(v->default_web), "%s", e->default_web_dir ? e->default_web_dir : "");
    snprintf(v->ini_path, sizeof(v->ini_path), "%s", e->ini_path ? e->ini_path : "");
    snprintf(v->php_cgi, sizeof(v->php_cgi), "%s", e->php_cgi ? e->php_cgi : "");
    v->port = e->port; v->https_port = e->https_port; v->mysql_port = e->mysql_port;
    v->php_on = e->php_on; v->mysql_on = e->mysql_on; v->have_composer = e->have_composer; v->have_npm = e->have_npm;
    v->have_php = e->have_php; v->have_editor = e->have_editor;
    v->nphp = 0;
    for (int i = 0; i < e->n_php && v->nphp < MAX_PHP; i++) snprintf(v->php[v->nphp++], sizeof(v->php[0]), "%s", e->php_versions[i]);
    SiteInfo* s = NULL;
    int n = sites_list(v->web_dir, v->ini_path, &s);
    if (n < 0) return;
    CardHit* h = calloc((size_t)(n ? n : 1), sizeof(CardHit));
    if (!h) { sites_free(s); return; }
    sites_free(v->sites);
    free(v->hits);
    v->sites = s; v->n = n; v->hits = h;
    if (v->menu_site >= n) v->menu = MENU_NONE;
    if (!v->mig_looked) {                                // una volta sola: guarda nelle cartelle note
        char roots[4][1024];
        v->mig_looked = true;
        if (migrate_find(roots, 4) > 0) {
            snprintf(v->mig_root, sizeof(v->mig_root), "%s", roots[0]);
            v->mig_kind = migrate_detect(roots[0]);
        }
    }
}

static void site_url(const SitesView* v, const SiteInfo* s, bool https, char* out, size_t n) {
    snprintf(out, n, "%s://%s.localhost:%d/", https ? "https" : "http", s->name, https ? v->https_port : v->port);
}

// ── schede ──────────────────────────────────────────────────────

static void chip(SitesView* v, int* x, int y, const char* t, Color fg, Color bg) {
    t = tr(t);
    int w = text_w(v, t, TH_FONT_SMALL, FONT_UI_BOLD) + 14;
    platform_fill_rect_rounded(v->win, (Rect){*x, y, w, 20}, bg, 10);
    platform_draw_text_ex(v->win, t, -1, (Point){*x + 7, ui_text_y(v->win, (Rect){0, y, 0, 20}, TH_FONT_SMALL, FONT_UI_BOLD)}, fg, TH_FONT_SMALL, FONT_UI_BOLD);
    *x += w + 6;
}

static void draw_card(SitesView* v, int i, Rect c) {
    PlatformWindow* win = v->win;
    const SiteInfo* s = &v->sites[i];
    CardHit* h = &v->hits[i];
    memset(h, 0, sizeof(*h));
    h->card = c;
    bool hov = in_rect(c, v->mx, v->my);
    ui_round_box(win, c, TH_SURFACE, hov ? TH_BORDER_STRONG : TH_BORDER, 10);
    // titolo e tipo
    Color dot = s->kind == SITE_PROXY ? TH_WARNING : TH_SUCCESS;
    ui_circle(win, c.x + 18, c.y + 22, 4, dot);
    char title[96];
    snprintf(title, sizeof(title), "%s.localhost", s->name);
    const char* kind = tr(s->kind == SITE_PROXY ? "dev server" : s->kind == SITE_NAMED_FOLDER ? "folder" : "web folder");
    int kw = text_w(v, kind, TH_FONT_SMALL, FONT_UI);
    ui_text_clipped(win, title, c.x + 30, c.y + 13, c.w - 52 - kw, TH_TEXT, TH_FONT_UI + 1, FONT_UI_BOLD);
    platform_draw_text_ex(win, kind, -1, (Point){c.x + c.w - 16 - kw, c.y + 16}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    // percorso o indirizzo
    char tgt[1100];
    if (s->kind == SITE_PROXY) snprintf(tgt, sizeof(tgt), "\xe2\x86\x92 %s", s->target);
    else snprintf(tgt, sizeof(tgt), "%s%s", s->target, s->has_public ? "/public" : "");
    ui_text_clipped(win, tgt, c.x + 16, c.y + 42, c.w - 32, TH_TEXT_DIM, TH_FONT_SMALL, FONT_MONO);
    // stato: PHP, database, processo
    int x = c.x + 14, y = c.y + 66;
    if (s->kind != SITE_PROXY) {
        char pl[48];
        snprintf(pl, sizeof(pl), "PHP %s", s->php[0] ? s->php : "default");
        int w = text_w(v, pl, TH_FONT_SMALL, FONT_UI_BOLD) + 30;          // posto per la freccia del menu
        h->php = (Rect){x, y, w, 20};
        bool ph = in_rect(h->php, v->mx, v->my);
        Color fg = ph ? TH_TEXT : TH_ACCENT_TEXT;
        platform_fill_rect_rounded(win, h->php, ph ? TH_HOVER : TH_ACCENT_SOFT, 10);
        platform_draw_text_ex(win, pl, -1, (Point){x + 8, ui_text_y(win, h->php, TH_FONT_SMALL, FONT_UI_BOLD)}, fg, TH_FONT_SMALL, FONT_UI_BOLD);
        ui_icon_chevron(win, x + w - 12, y + 10, 7, CHEVRON_DOWN, fg);
        x += w + 6;
    }
    if (s->db[0]) { char dl[SV_MAX_NAME_LEN + 4]; snprintf(dl, sizeof(dl), "DB %s", s->db); chip(v, &x, y, dl, TH_TEXT_MUTED, TH_SURFACE_2); }
    if (s->proc[0]) chip(v, &x, y, "runs a command", TH_TEXT_MUTED, TH_SURFACE_2);
    if (v->https_port) chip(v, &x, y, "HTTPS", TH_TEXT_MUTED, TH_SURFACE_2);
    if (!strcmp(v->share_site, s->name)) {               // U6: sul tunnel pubblico; un clic copia l'indirizzo
        int x0 = x;
        chip(v, &x, y, v->share_url[0] ? "Public \xe2\x80\x94 copy address" : "Opening the tunnel\xe2\x80\xa6", TH_ON_ACCENT, TH_SUCCESS);
        h->pub = (Rect){x0, y, x - x0 - 6, 20};
    }
    // azioni
    int by = c.y + c.h - 40, bx = c.x + 12;
    const char* labels[5] = { "Open", v->https_port ? "HTTPS" : NULL, s->kind != SITE_PROXY ? "Folder" : NULL, "Requests", "\xe2\x80\xa6" };
    Rect* rects[5] = { &h->open, &h->https, &h->folder, &h->req, &h->more };
    for (int k = 0; k < 5; k++) {
        if (!labels[k]) continue;
        int w = k == 4 ? 30 : text_w(v, labels[k], TH_FONT_SMALL + 1, FONT_UI) + 18;
        if (k == 4) bx = c.x + c.w - 12 - w;
        *rects[k] = (Rect){bx, by, w, 28};
        button(v, *rects[k], labels[k], k == 0 ? 0 : 3);
        bx += w + 4;
    }
}

static void draw_new_card(SitesView* v, Rect c) {
    PlatformWindow* win = v->win;
    v->new_card = c;
    bool hov = in_rect(c, v->mx, v->my);
    ui_round_box(win, c, hov ? TH_HOVER : TH_EDITOR_BG, hov ? TH_ACCENT : TH_BORDER_STRONG, 10);
    int cx = c.x + c.w / 2, cy = c.y + c.h / 2 - 12;
    ui_circle(win, cx, cy, 18, hov ? TH_ACCENT : TH_ACCENT_SOFT);
    Color pc = hov ? TH_ON_ACCENT : TH_ACCENT_TEXT;     // croce disegnata: il glifo «+» stava sopra il centro del cerchio
    platform_fill_rect(win, (Rect){cx - 8, cy - 1, 16, 2}, pc);
    platform_fill_rect(win, (Rect){cx - 1, cy - 8, 2, 16}, pc);
    text_center(win, (Rect){c.x, cy + 26, c.w, 22}, tr("New site"), hov ? TH_TEXT : TH_TEXT_MUTED, TH_FONT_UI, FONT_UI_BOLD);
}

void sites_view_draw(SitesView* v, Rect a) {
    if (!v) return;
    PlatformWindow* win = v->win;
    v->area = a;
    v->new_card = v->empty_btn = v->import_btn = v->tools_btn = v->php_banner_btn = (Rect){0, 0, 0, 0};
    platform_fill_rect(win, a, TH_EDITOR_BG);
    int head_w = a.w - 2 * PAD, hx = a.x + a.w - PAD;
    if (v->mig_root[0]) {                                // un'installazione di XAMPP / Laragon: si possono prendere i siti
        char lb[80];
        snprintf(lb, sizeof(lb), tr("Import from %s"), migrate_kind_name(v->mig_kind));
        int bw = text_w(v, lb, TH_FONT_SMALL + 1, FONT_UI) + 20;
        hx -= bw;
        v->import_btn = (Rect){hx, a.y + 8, bw, 26};
        button(v, v->import_btn, lb, 3);
        head_w -= bw + 12;
        hx -= 6;
    }
    {                                                    // strumenti: PHP, Composer, Node.js, Git, VS Code
        int bw = text_w(v, tr("Tools"), TH_FONT_SMALL + 1, FONT_UI) + 20;
        hx -= bw;
        v->tools_btn = (Rect){hx, a.y + 8, bw, 26};
        button(v, v->tools_btn, "Tools", 3);
        head_w -= bw + 12;
    }
    // riga d'intestazione: quanti siti e dove
    char head[1300];
    if (v->web_dir[0]) snprintf(head, sizeof(head), tr(v->n == 1 ? tr("%d site \xc2\xb7 web folder %s") : tr("%d sites \xc2\xb7 web folder %s")), v->n, v->web_dir);
    else snprintf(head, sizeof(head), tr(v->n == 1 ? tr("%d site \xc2\xb7 no web folder yet (New site creates one)") : tr("%d sites \xc2\xb7 no web folder yet (New site creates one)")), v->n);
    ui_text_clipped(win, head, a.x + PAD, a.y + 14, head_w, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
    if (v->status[0])
        ui_text_clipped(win, v->status, a.x + PAD, a.y + 34, a.w - 2 * PAD, v->status_err ? TH_ERROR : TH_SUCCESS, TH_FONT_SMALL + 1, FONT_UI);
    else if (!v->have_php) {                             // senza php-cgi i siti PHP non vanno: lo si dice, con il rimedio
        const char* bl = tr("Get PHP");
        int bw = text_w(v, bl, TH_FONT_SMALL + 1, FONT_UI) + 20;
        const char* msg = tr("PHP is not installed: PHP sites will not run");
        int mw = SV_MIN(text_w(v, msg, TH_FONT_SMALL + 1, FONT_UI), a.w - 2 * PAD - bw - 10);
        ui_text_clipped(win, msg, a.x + PAD, a.y + 34, mw, TH_WARNING, TH_FONT_SMALL + 1, FONT_UI);
        v->php_banner_btn = (Rect){a.x + PAD + mw + 10, a.y + 30, bw, 24};
        button(v, v->php_banner_btn, "Get PHP", 3);
    }
    int top = a.y + 58;
    if (!v->n) {                                         // stato vuoto: un invito
        int cx = a.x + a.w / 2, cy = a.y + a.h / 2 - 40;
        ui_icon_logo(win, cx, cy - 30, 40);
        text_center(win, (Rect){a.x, cy + 6, a.w, 26}, tr("No sites yet"), TH_TEXT, 17, FONT_UI_BOLD);
        char t[160];
        snprintf(t, sizeof(t), tr("A site is a folder served at http://NAME.localhost:%d/, with PHP and its own database if you want"), v->port);
        text_center(win, (Rect){a.x, cy + 34, a.w, 20}, t, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
        int bw = text_w(v, tr("New site"), TH_FONT_UI, FONT_UI_BOLD) + 40;
        v->empty_btn = (Rect){cx - bw / 2, cy + 66, bw, 38};
        button(v, v->empty_btn, "New site", 1);
        v->content_h = 0;
        return;
    }
    int cols = SV_MAX(1, (a.w - 2 * PAD + GAP) / (CARD_W + GAP));
    int cw = (a.w - 2 * PAD - (cols - 1) * GAP) / cols;
    int rows = (v->n + 1 + cols - 1) / cols;
    v->content_h = rows * (CARD_H + GAP);
    v->scroll = SV_CLAMP(v->scroll, 0, SV_MAX(0, v->content_h - (a.y + a.h - top)));
    platform_set_clip(win, (Rect){a.x, top, a.w, a.y + a.h - top});
    for (int k = 0; k <= v->n; k++) {
        int col = k % cols, row = k / cols;
        Rect c = { a.x + PAD + col * (cw + GAP), top + row * (CARD_H + GAP) - v->scroll, cw, CARD_H };
        if (k == 0) draw_new_card(v, c);
        else draw_card(v, k - 1, c);
    }
    for (int i = 0; i < v->n; i++)                       // fuori dalla parte visibile: niente clic
        if (v->hits[i].card.y + CARD_H <= top || v->hits[i].card.y >= a.y + a.h) memset(&v->hits[i], 0, sizeof(CardHit));
    platform_reset_clip(win);
}

// ── menu ────────────────────────────────────────────────────────

static void menu_add(SitesView* v, int id, const char* label) {
    if (v->menu_n >= (int)(sizeof(v->menu_id) / sizeof(v->menu_id[0]))) return;
    v->menu_id[v->menu_n] = id;
    snprintf(v->menu_label[v->menu_n], sizeof(v->menu_label[0]), "%s", label);
    v->menu_n++;
}

static bool wp_define(const SiteInfo* s, const char* key, char* out, size_t n);

static void menu_open(SitesView* v, int kind, int site, Rect anchor) {
    v->menu = kind; v->menu_site = site; v->menu_n = 0;
    const SiteInfo* s = &v->sites[site];
    if (kind == MENU_PHP) {
        menu_add(v, MI_PHP_DEFAULT, "Default PHP");
        for (int i = 0; i < v->nphp; i++) { char l[48]; snprintf(l, sizeof(l), "PHP %s", v->php[i]); menu_add(v, MI_PHP_DEFAULT + 1 + i, l); }
    } else {
        menu_add(v, MI_COPY_URL, "Copy address");
        char tmp[8];
        if (s->has_env || wp_define(s, "DB_NAME", tmp, sizeof(tmp))) menu_add(v, MI_COPY_PW, "Copy database password");
        if (v->have_editor && s->kind != SITE_PROXY) menu_add(v, MI_EDITOR, "Open in VS Code");
        menu_add(v, MI_SHARE, v->cf_thread && !strcmp(v->cf_site, s->name) ? "Cancel the download"
                              : strcmp(v->share_site, s->name) ? "Share on the Internet" : "Stop sharing");
        char hl[48];
        v->p_hosts_add = !sites_hosts_file_has(sites_hosts_path(), s->name);
        snprintf(hl, sizeof(hl), tr(v->p_hosts_add ? "Use %.20s.test (admin password)" : "Stop using %.20s.test"), s->name);
        menu_add(v, MI_HOSTS, hl);
        if (s->kind != SITE_FOLDER) menu_add(v, MI_REMOVE, "Remove from the list");
    }
    int w = 230, h = v->menu_n * 30 + 8;
    for (int i = 0; i < v->menu_n; i++)     // la voce più lunga ci sta: testo a +12 dentro la riga, riga a +4 nel menu
        w = SV_MAX(w, platform_measure_text_ex(v->win, tr(v->menu_label[i]), -1, TH_FONT_UI, FONT_UI) + 32);
    v->menu_rect = (Rect){anchor.x, anchor.y + anchor.h + 4, w, h};
}

static void draw_menu(SitesView* v, int W, int H) {
    if (v->menu == MENU_NONE) return;
    PlatformWindow* win = v->win;
    Rect m = v->menu_rect;
    if (m.x + m.w > W - 8) m.x = W - 8 - m.w;
    if (m.y + m.h > H - 8) m.y = m.y - m.h - 36;
    v->menu_rect = m;
    ui_round_box(win, m, TH_ELEVATED, TH_BORDER_STRONG, 8);
    for (int i = 0; i < v->menu_n; i++) {
        Rect r = { m.x + 4, m.y + 4 + i * 30, m.w - 8, 28 };
        v->menu_item[i] = r;
        if (in_rect(r, v->mx, v->my)) platform_fill_rect_rounded(win, r, TH_HOVER, 5);
        Color c = v->menu_id[i] == MI_REMOVE ? TH_ERROR : TH_TEXT;
        platform_draw_text_ex(win, tr(v->menu_label[i]), -1, (Point){r.x + 12, ui_text_y(win, r, TH_FONT_UI, FONT_UI)}, c, TH_FONT_UI, FONT_UI);
    }
}

// valore di define( 'KEY', 'valore' ) in wp-config.php di un sito; false se non c'è
static bool wp_define(const SiteInfo* s, const char* key, char* out, size_t n) {
    char p[1200], line[600], pat[64];
    snprintf(p, sizeof(p), "%s/wp-config.php", s->target);
    snprintf(pat, sizeof(pat), "'%s'", key);
    FILE* f = fopen(p, "rb");
    if (!f) return false;
    bool ok = false;
    while (!ok && fgets(line, sizeof(line), f)) {
        char* k = strstr(line, pat);
        if (!k || !strstr(line, "define")) continue;
        char* a = strchr(k + strlen(pat), '\'');
        char* b = a ? strchr(a + 1, '\'') : NULL;
        if (b) { snprintf(out, n, "%.*s", (int)(b - a - 1), a + 1); ok = true; }
    }
    fclose(f);
    return ok;
}

// DB_PASSWORD del .env di un sito (o di wp-config.php) in out; false se non c'è
static bool env_password(const SiteInfo* s, char* out, size_t n) {
    if (wp_define(s, "DB_PASSWORD", out, n)) return true;
    char p[1200];
    snprintf(p, sizeof(p), "%s/.env", s->target);
    FILE* f = fopen(p, "rb");
    if (!f) return false;
    char line[600];
    bool ok = false;
    while (!ok && fgets(line, sizeof(line), f))
        if (!strncmp(line, "DB_PASSWORD=", 12)) { line[strcspn(line, "\r\n")] = '\0'; snprintf(out, n, "%.199s", line + 12); ok = true; }
    fclose(f);
    return ok;
}

// ── procedura ───────────────────────────────────────────────────

static void wiz_open(SitesView* v) {
    v->wiz = true; v->step = 0; v->tpl = -1; v->php_sel = -1; v->make_db = false; v->done = false;
    v->wiz_err[0] = '\0';
    line_edit_set_text(v->le_name, "");
    line_edit_set_text(v->le_web, v->web_dir[0] ? v->web_dir : v->default_web);
    line_edit_set_text(v->le_folder, "");
    line_edit_set_text(v->le_port, "5173");
    line_edit_set_text(v->le_cmd, "");
    v->menu = MENU_NONE;
}

static LineEdit* wiz_fields(SitesView* v, LineEdit** out) {   // campi del passo 2 per il modello scelto
    int n = 0;
    out[n++] = v->le_name;
    if (tpl_web(v->tpl)) out[n++] = v->le_web;
    if (v->tpl == TPL_EXISTING) out[n++] = v->le_folder;
    if (v->tpl == TPL_DEVSERVER) { out[n++] = v->le_port; out[n++] = v->le_cmd; }
    if (tpl_node(v->tpl)) out[n++] = v->le_port;
    out[n] = NULL;
    return out[0];
}

static void focus_only(SitesView* v, LineEdit* le) {
    LineEdit* all[5] = { v->le_name, v->le_web, v->le_folder, v->le_port, v->le_cmd };
    for (int i = 0; i < 5; i++) line_edit_focus(all[i], all[i] == le);
}

static LineEdit* focused(SitesView* v) {
    LineEdit* all[5] = { v->le_name, v->le_web, v->le_folder, v->le_port, v->le_cmd };
    for (int i = 0; i < 5; i++) if (all[i]->base.visible && line_edit_focused(all[i])) return all[i];
    return NULL;
}

static bool name_used(const SitesView* v, const char* name) {
    for (int i = 0; i < v->n; i++) if (!strcasecmp(v->sites[i].name, name)) return true;
    return false;
}

// il passo corrente si può lasciare? (messaggio in wiz_err)
static bool step_ok(SitesView* v) {
    v->wiz_err[0] = '\0';
    if (v->step == 0 && v->tpl < 0) { snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("Choose what to create")); return false; }
    if (v->step == 1) {
        const char* nm = v->le_name->text;
        if (!site_name_ok(nm)) { snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("Name: lowercase letters, digits and '-' (up to 63)")); return false; }
        if (name_used(v, nm)) { snprintf(v->wiz_err, sizeof(v->wiz_err), tr("A site called %.63s already exists"), nm); return false; }
        if (tpl_web(v->tpl) && !v->le_web->text[0]) { snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("Choose the web folder")); return false; }
        if (v->tpl == TPL_EXISTING && !v->le_folder->text[0]) { snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("Write the folder of the project")); return false; }
        if (v->tpl == TPL_DEVSERVER || tpl_node(v->tpl)) {
            int p = atoi(v->le_port->text);
            if (p <= 0 || p > 65535) { snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("Port: 1-65535")); return false; }
        }
    }
    return true;
}

static void wiz_prepare(SitesView* v) {                  // copia dei campi per sites_view_apply
    snprintf(v->p_name, sizeof(v->p_name), "%.63s", v->le_name->text);
    snprintf(v->p_web, sizeof(v->p_web), "%s", v->le_web->text);
    snprintf(v->p_folder, sizeof(v->p_folder), "%s", v->le_folder->text);
    snprintf(v->p_cmd, sizeof(v->p_cmd), "%s", v->le_cmd->text);
    snprintf(v->p_php, sizeof(v->p_php), "%s", v->php_sel >= 0 && v->php_sel < v->nphp ? v->php[v->php_sel] : "");
    for (size_t n = strlen(v->p_web); n > 1 && (v->p_web[n - 1] == '/' || v->p_web[n - 1] == '\\'); n--) v->p_web[n - 1] = '\0';
    memset(&v->req, 0, sizeof(v->req));
    v->req.tpl = (SiteTemplate)v->tpl;
    v->req.name = v->p_name;
    v->req.web_dir = v->p_web;
    v->req.ini_path = v->ini_path;
    v->req.folder = v->p_folder;
    v->req.port = atoi(v->le_port->text);
    v->req.command = v->p_cmd;
    v->req.php = v->p_php;
    v->req.make_db = v->tpl == TPL_WORDPRESS || (v->make_db && (tpl_php(v->tpl) || tpl_node(v->tpl)));
    v->req.mysql_port = v->mysql_port > 0 ? v->mysql_port : 3306;
    v->pend = PEND_CREATE;
}

static void field(SitesView* v, LineEdit* le, const char* label, int x, int y, int w) {
    platform_draw_text_ex(v->win, tr(label), -1, (Point){x, y}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    le->base.bounds = (Rect){x, y + 18, w, 32};
    le->base.visible = true;
    widget_draw((Widget*)le, v->win);
}

// campo cartella: come field, con "Browse…" a destra
static void field_dir(SitesView* v, LineEdit* le, Rect* browse, const char* label, int x, int y, int w) {
    const char* b = "Browse\xe2\x80\xa6";
    int bw = text_w(v, tr(b), TH_FONT_UI, FONT_UI) + 28;
    field(v, le, label, x, y, w - bw - 8);
    *browse = (Rect){x + w - bw, y + 18, bw, 32};
    button(v, *browse, b, 0);
}

static void checkbox(PlatformWindow* win, int cx, int cy, bool on, bool hover) {
    Rect b = { cx - 8, cy - 8, 16, 16 };
    ui_round_box(win, b, on ? TH_ACCENT : TH_SURFACE, on ? TH_ACCENT : hover ? TH_ACCENT : TH_BORDER_STRONG, 4);
    if (on) ui_icon_check(win, cx, cy, 11, TH_ON_ACCENT);
}

static void draw_steps(SitesView* v, Rect P) {           // indicatore 1-2-3
    static const char* const S[3] = { "What", "Name & settings", "Database" };
    int x = P.x + 24, y = P.y + 54;
    for (int i = 0; i < 3; i++) {
        bool on = i == v->step, past = i < v->step || v->done;
        Color c = on ? TH_ACCENT : past ? TH_SUCCESS : TH_BORDER_STRONG;
        ui_circle(v->win, x + 10, y + 10, 10, c);
        char d[4];
        snprintf(d, sizeof(d), "%d", i + 1);
        text_center(v->win, (Rect){x, y, 20, 20}, d, on || past ? TH_ON_ACCENT : TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        const char* name = tr(S[i]);
        platform_draw_text_ex(v->win, name, -1, (Point){x + 26, ui_text_y(v->win, (Rect){0, y, 0, 20}, TH_FONT_SMALL + 1, on ? FONT_UI_BOLD : FONT_UI)},
                              on ? TH_TEXT : TH_TEXT_DIM, TH_FONT_SMALL + 1, on ? FONT_UI_BOLD : FONT_UI);
        x += 26 + text_w(v, name, TH_FONT_SMALL + 1, FONT_UI_BOLD) + 28;
    }
}

static bool tpl_enabled(const SitesView* v, int i) { return tpl_node(i) ? v->have_npm : (i != TPL_LARAVEL && i != TPL_SYMFONY && i != TPL_DRUPAL) || v->have_composer; }

// spezzata da coordinate in unità di s/2 attorno a (cx,cy)
static void tpl_pl(PlatformWindow* w, float cx, float cy, float h, const float* p, int n, Color c) {
    for (int i = 0; i + 1 < n; i++)
        ui_line(w, cx + p[i * 2] * h, cy + p[i * 2 + 1] * h, cx + p[i * 2 + 2] * h, cy + p[i * 2 + 3] * h, 1.5f, c);
}

// icone generiche dei modelli (non i marchi dei progetti): pagina, </>, cartella, terminale, matita, livelli, { }, moduli
static void tpl_icon(PlatformWindow* w, int t, float cx, float cy, float s, Color c) {
    float h = s / 2;
    switch (t) {
    case TPL_STATIC: {
        static const float pg[] = { -.6f,-.9f, .25f,-.9f, .6f,-.55f, .6f,.9f, -.6f,.9f, -.6f,-.9f };
        static const float fd[] = { .25f,-.9f, .25f,-.55f, .6f,-.55f };
        tpl_pl(w, cx, cy, h, pg, 6, c); tpl_pl(w, cx, cy, h, fd, 3, c);
        ui_line(w, cx - .3f * h, cy, cx + .3f * h, cy, 1.5f, c);
        ui_line(w, cx - .3f * h, cy + .4f * h, cx + .3f * h, cy + .4f * h, 1.5f, c);
        break; }
    case TPL_PHP: {
        static const float l[] = { -.45f,-.5f, -.9f,0, -.45f,.5f }, r[] = { .45f,-.5f, .9f,0, .45f,.5f }, sl[] = { .15f,-.75f, -.15f,.75f };
        tpl_pl(w, cx, cy, h, l, 3, c); tpl_pl(w, cx, cy, h, r, 3, c); tpl_pl(w, cx, cy, h, sl, 2, c);
        break; }
    case TPL_EXISTING: {
        static const float f[] = { -.9f,-.65f, -.3f,-.65f, -.1f,-.4f, .9f,-.4f, .9f,.7f, -.9f,.7f, -.9f,-.65f };
        static const float in[] = { -.9f,-.15f, .9f,-.15f };
        tpl_pl(w, cx, cy, h, f, 7, c); tpl_pl(w, cx, cy, h, in, 2, c);
        break; }
    case TPL_DEVSERVER: {
        static const float b[] = { -.9f,-.75f, .9f,-.75f, .9f,.75f, -.9f,.75f, -.9f,-.75f };
        static const float pr[] = { -.55f,-.3f, -.2f,0, -.55f,.3f }, u[] = { .05f,.35f, .5f,.35f };
        tpl_pl(w, cx, cy, h, b, 5, c); tpl_pl(w, cx, cy, h, pr, 3, c); tpl_pl(w, cx, cy, h, u, 2, c);
        break; }
    case TPL_WORDPRESS: {
        static const float p[] = { -.75f,.75f, -.65f,.3f, .45f,-.8f, .8f,-.45f, -.3f,.65f, -.75f,.75f };
        static const float e[] = { .25f,-.6f, .6f,-.25f }, base[] = { .05f,.8f, .85f,.8f };
        tpl_pl(w, cx, cy, h, p, 6, c); tpl_pl(w, cx, cy, h, e, 2, c); tpl_pl(w, cx, cy, h, base, 2, c);
        break; }
    case TPL_LARAVEL:
        for (int k = 0; k < 3; k++) {
            float d = (k - 1) * .42f;
            float q[] = { -.85f,d, 0,d - .4f, .85f,d, 0,d + .4f, -.85f,d };
            tpl_pl(w, cx, cy, h, q, k == 0 ? 5 : 3, k == 0 ? c : ui_alpha(c, (uint8_t)(c.a * (k == 1 ? .8f : .6f))));
        }
        break;
    case TPL_SYMFONY: {
        static const float l[] = { -.3f,-.85f, -.55f,-.75f, -.55f,-.15f, -.85f,0, -.55f,.15f, -.55f,.75f, -.3f,.85f };
        static const float r[] = { .3f,-.85f, .55f,-.75f, .55f,-.15f, .85f,0, .55f,.15f, .55f,.75f, .3f,.85f };
        tpl_pl(w, cx, cy, h, l, 7, c); tpl_pl(w, cx, cy, h, r, 7, c);
        ui_circle(w, (int)cx, (int)cy, (int)(s * .08f + 1), c);
        break; }
    case TPL_NEXTJS: {                                    // freccia "avanti" in un riquadro
        static const float b[] = { -.85f,-.85f, .85f,-.85f, .85f,.85f, -.85f,.85f, -.85f,-.85f };
        static const float a[] = { -.4f,-.45f, .35f,0, -.4f,.45f };
        tpl_pl(w, cx, cy, h, b, 5, c); tpl_pl(w, cx, cy, h, a, 3, c);
        break; }
    case TPL_SVELTEKIT: {                                 // fulmine
        static const float z[] = { .25f,-.9f, -.45f,.1f, .05f,.1f, -.25f,.9f, .45f,-.1f, -.05f,-.1f, .25f,-.9f };
        tpl_pl(w, cx, cy, h, z, 7, c);
        break; }
    default: {
        int g = (int)(s * .38f), sp = (int)(s * .1f) + 1;
        for (int k = 0; k < 4; k++)
            platform_fill_rect_rounded(w, (Rect){ (int)cx - g - sp / 2 + (k % 2) * (g + sp), (int)cy - g - sp / 2 + (k / 2) * (g + sp), g, g },
                                       k == 3 ? ui_alpha(c, (uint8_t)(c.a * .55f)) : c, 2);
        break; }
    }
}

static void draw_step1(SitesView* v, Rect P) {
    // due colonne, testo a destra dell'icona; le cinque righe si dividono l'altezza che resta sopra Back / Next
    int tw = (P.w - 48 - 14) / 2, y0 = P.y + 100, room = (P.h - 100 - 92 - 4 * 8) / 5, size = TH_FONT_SMALL + 1;
    int title_h = platform_text_height(v->win, TH_FONT_UI + 1, FONT_UI_BOLD) + 3, text_h = platform_text_height(v->win, size, FONT_UI), full_h[NTPL];
    const char* text[NTPL];
    for (int i = 0; i < NTPL; i++) {
        text[i] = tr(tpl_enabled(v, i) ? TPL_TEXT[i] : tpl_node(i) ? "Needs Node.js: click to open nodejs.org" : "Needs Composer: click to open getcomposer.org");
        full_h[i] = ui_text_wrap(v->win, text[i], 0, 0, tw - 70, (Color){0}, size);   // trasparente: misura soltanto
        if (title_h + full_h[i] + 8 <= room) text_h = SV_MAX(text_h, full_h[i]);
    }
    int th = SV_MIN(title_h + text_h + 20, room), top = (th - title_h - text_h) / 2;
    for (int i = 0; i < NTPL; i++) {
        Rect r = { P.x + 24 + (i % 2) * (tw + 14), y0 + (i / 2) * (th + 8), tw, th };
        v->tpl_rect[i] = r;
        bool en = tpl_enabled(v, i), on = v->tpl == i, hov = in_rect(r, v->mx, v->my);
        // senza Composer la scheda resta spenta, ma un clic apre la pagina per scaricarlo
        ui_round_box(v->win, r, on ? TH_ACCENT_SOFT : hov ? TH_HOVER : TH_EDITOR_BG, on ? TH_ACCENT : !en && hov ? TH_WARNING : TH_BORDER, 10);
        Rect ic = { r.x + 12, r.y + (th - 30) / 2, 30, 30 };
        int x = r.x + 54, y = r.y + top;
        Color c = en ? TH_TEXT_DIM : TH_WARNING;
        platform_fill_rect_rounded(v->win, ic, on ? ui_alpha(TH_ACCENT, 60) : TH_SURFACE_2, 8);
        tpl_icon(v->win, i, ic.x + 15.f, ic.y + 15.f, 16, !en ? TH_TEXT_FAINT : on ? TH_ACCENT_TEXT : TH_TEXT_MUTED);
        platform_draw_text_ex(v->win, tr(TPL_TITLE[i]), -1, (Point){x, y}, !en ? TH_TEXT_FAINT : on ? TH_ACCENT_TEXT : TH_TEXT, TH_FONT_UI + 1, FONT_UI_BOLD);
        if (i >= TPL_WORDPRESS)                            // scaricati dalla rete: lo si dice subito
            platform_draw_text_ex(v->win, tr("download"), -1, (Point){r.x + r.w - 16 - text_w(v, tr("download"), TH_FONT_SMALL, FONT_UI), y + 1}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
        // finestra bassa: la descrizione che non ci sta resta su una riga, tagliata con "…"
        if (full_h[i] > text_h) ui_text_clipped(v->win, text[i], x, y + title_h, tw - 70, c, size, FONT_UI);
        else ui_text_wrap(v->win, text[i], x, y + title_h, tw - 70, c, size);
    }
}

static void draw_step2(SitesView* v, Rect P) {
    int x = P.x + 24, w = P.w - 48, y = P.y + 100;
    field(v, v->le_name, "SITE NAME", x, y, w / 2 - 8);
    char prev[200];
    const char* nm = v->le_name->text;
    bool ok = site_name_ok(nm) && !name_used(v, nm);
    snprintf(prev, sizeof(prev), "http://%.63s.localhost:%d/", nm[0] ? nm : "name", v->port);
    platform_draw_text_ex(v->win, prev, -1, (Point){x + w / 2 + 8, y + 26}, nm[0] && ok ? TH_ACCENT_TEXT : TH_TEXT_FAINT, TH_FONT_SMALL + 1, FONT_MONO);
    if (nm[0]) {
        const char* why = !site_name_ok(nm) ? "lowercase letters, digits and '-'" : !ok ? "already used" : "available";
        platform_draw_text_ex(v->win, why, -1, (Point){x + w / 2 + 8, y + 46}, ok ? TH_SUCCESS : TH_ERROR, TH_FONT_SMALL, FONT_UI);
    }
    y += 70;
    if (tpl_web(v->tpl)) {
        field_dir(v, v->le_web, &v->browse_web, v->web_dir[0] ? "WEB FOLDER (sites are created here)" : "WEB FOLDER (created and used from now on)", x, y, w);
        y += 70;
    }
    if (v->tpl == TPL_EXISTING) { field_dir(v, v->le_folder, &v->browse_folder, "PROJECT FOLDER (Laravel: the folder that contains public/)", x, y, w); y += 70; }
    if (v->tpl == TPL_DEVSERVER) {
        field(v, v->le_port, "PORT OF THE DEV SERVER", x, y, 160);
        field(v, v->le_cmd, "COMMAND TO KEEP RUNNING (optional, started in the project folder)", x + 176, y, w - 176);
        y += 70;
    }
    if (tpl_node(v->tpl)) { field(v, v->le_port, "PORT OF npm run dev", x, y, 160); y += 70; }
    memset(v->php_chip, 0, sizeof(v->php_chip));
    if (tpl_php(v->tpl)) {
        platform_draw_text_ex(v->win, tr("PHP VERSION"), -1, (Point){x, y}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
        int cx = x;
        for (int i = -1; i < v->nphp; i++) {
            char l[40];
            snprintf(l, sizeof(l), i < 0 ? "Default" : "PHP %s", i < 0 ? "" : v->php[i]);
            int cw = text_w(v, l, TH_FONT_SMALL + 1, FONT_UI_BOLD) + 24;
            Rect r = { cx, y + 18, cw, 30 };
            v->php_chip[i + 1] = r;
            bool on = v->php_sel == i, hov = in_rect(r, v->mx, v->my);
            ui_round_box(v->win, r, on ? TH_ACCENT_SOFT : hov ? TH_HOVER : TH_SURFACE, on ? TH_ACCENT : TH_BORDER, 15);
            text_center(v->win, r, l, on ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_SMALL + 1, on ? FONT_UI_BOLD : FONT_UI);
            cx += cw + 8;
        }
        if (!v->nphp)
            platform_draw_text_ex(v->win, tr("only one PHP installed"), -1, (Point){cx, y + 26}, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    }
}

static void draw_step3(SitesView* v, Rect P) {
    int x = P.x + 24, w = P.w - 48, y = P.y + 100;
    bool db_ok = tpl_php(v->tpl) || tpl_node(v->tpl);
    v->db_box = (Rect){0, 0, 0, 0};
    if (v->tpl == TPL_WORDPRESS) v->make_db = true;      // WordPress senza database non si installa
    if (db_ok) {
        Rect row = { x, y, w, 30 };                        // (WordPress: sempre spuntata, non cliccabile)
        v->db_box = v->tpl == TPL_WORDPRESS ? (Rect){0, 0, 0, 0} : row;
        checkbox(v->win, x + 9, y + 15, v->make_db, in_rect(v->db_box, v->mx, v->my));
        platform_draw_text_ex(v->win, v->tpl == TPL_WORDPRESS ? tr("Create its database (WordPress needs one)") : tr("Create a database for this site"), -1, (Point){x + 28, ui_text_y(v->win, row, TH_FONT_UI, FONT_UI_BOLD)},
                              TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
        y += 38;
        char dbn[64];
        snprintf(dbn, sizeof(dbn), "%.63s", v->le_name->text);
        for (char* q = dbn; *q; q++) if (*q == '-') *q = '_';
        char t[400];
        if (v->tpl == TPL_WORDPRESS)
            snprintf(t, sizeof(t), tr("Database and user %s with a random password, written to wp-config.php with new security keys."), dbn);
        else if (v->tpl == TPL_LARAVEL)
            snprintf(t, sizeof(t), tr("Database and user %s with a random password, written to the DB_* lines of Laravel's .env."), dbn);
        else if (tpl_node(v->tpl))
            snprintf(t, sizeof(t), tr("Database and user %s with a random password, written to %s as DATABASE_URL (and DB_HOST, DB_PORT...)."),
                     dbn, v->tpl == TPL_NEXTJS ? ".env.local" : ".env");
        else
            snprintf(t, sizeof(t), tr("Database and user %s with a random password, written to .env in the site folder "
                     "(DB_HOST, DB_PORT, DB_DATABASE, DB_USERNAME, DB_PASSWORD)."), dbn);
        y += text_wrap(v->win, t, x + 28, y, w - 28, v->make_db ? TH_TEXT_DIM : TH_TEXT_FAINT, TH_FONT_SMALL + 1) + 6;
        if (v->make_db && !v->mysql_on) {
            snprintf(t, sizeof(t), tr("The MySQL protocol will be turned on (port %d) so the site can connect."), v->mysql_port > 0 ? v->mysql_port : 3306);
            ui_text_clipped(v->win, t, x + 28, y, w - 28, TH_WARNING, TH_FONT_SMALL + 1, FONT_UI);
            y += 22;
        }
    } else {
        ui_text_clipped(v->win, v->tpl == TPL_DEVSERVER ? tr("A dev server keeps its own database settings: nothing to create here.")
                                                        : tr("A static site has no database."),
                        x, y, w, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
        y += 26;
    }
    if (v->tpl == TPL_WORDPRESS || v->tpl == TPL_LARAVEL || v->tpl == TPL_SYMFONY || v->tpl == TPL_DRUPAL) {
        ui_text_clipped(v->win, v->tpl == TPL_WORDPRESS ? tr("Downloads WordPress (about 30 MB) from wordpress.org and checks its SHA-1.")
                                                        : tr("Runs composer create-project: needs internet, takes a few minutes."),
                        x, y, w, TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI);
        y += 22;
    }
    if (tpl_node(v->tpl)) {
        ui_text_clipped(v->win, tr("Runs npx and npm install: needs internet, takes a few minutes."),
                        x, y, w, TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI);
        y += 22;
    }
    if (tpl_php(v->tpl) && !v->php_on) {
        ui_text_clipped(v->win, tr("PHP will be turned on."), x + (db_ok ? 28 : 0), y, w, TH_WARNING, TH_FONT_SMALL + 1, FONT_UI);
        y += 22;
    }
    // riepilogo
    y += 12;
    platform_fill_rect(v->win, (Rect){x, y, w, 1}, TH_BORDER);
    y += 14;
    char s1[300], s2[1200];
    snprintf(s1, sizeof(s1), "%s  \xc2\xb7  http://%.63s.localhost:%d/", tr(TPL_TITLE[v->tpl]), v->le_name->text, v->port);
    if (v->tpl == TPL_DEVSERVER) snprintf(s2, sizeof(s2), tr("Forwards to http://127.0.0.1:%s%s%s"), v->le_port->text, v->le_cmd->text[0] ? tr(", runs ") : "", v->le_cmd->text);
    else if (tpl_node(v->tpl)) snprintf(s2, sizeof(s2), tr("Creates %s/%s, runs npm run dev on port %s"), v->le_web->text, v->le_name->text, v->le_port->text);
    else if (v->tpl == TPL_EXISTING) snprintf(s2, sizeof(s2), tr("Serves %s"), v->le_folder->text);
    else if (v->tpl == TPL_LARAVEL) snprintf(s2, sizeof(s2), tr("Creates %s/%s, serves its public/"), v->le_web->text, v->le_name->text);
    else if (v->tpl == TPL_SYMFONY) snprintf(s2, sizeof(s2), tr("Creates %s/%s, serves its public/"), v->le_web->text, v->le_name->text);
    else if (v->tpl == TPL_DRUPAL) snprintf(s2, sizeof(s2), tr("Creates %s/%s, serves its web/"), v->le_web->text, v->le_name->text);
    else snprintf(s2, sizeof(s2), tr("Creates %s/%s"), v->le_web->text, v->le_name->text);
    ui_text_clipped(v->win, s1, x, y, w, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
    ui_text_clipped(v->win, s2, x, y + 22, w, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
}

static void draw_done(SitesView* v, Rect P) {
    int cx = P.x + P.w / 2, y = P.y + 120;
    v->done_open = v->done_folder_btn = v->done_link = (Rect){0, 0, 0, 0};
    ui_circle(v->win, cx, y, 24, v->done_ok ? TH_SUCCESS : TH_ERROR);
    if (v->done_ok) ui_icon_check(v->win, cx, y, 22, TH_ON_ACCENT);
    else ui_icon_cross(v->win, cx, y, 16, TH_ON_ACCENT);
    char t[200];
    if (v->done_ok) snprintf(t, sizeof(t), "%s.localhost is ready", v->p_name);
    else snprintf(t, sizeof(t), "%s", tr("The site was not created"));
    text_center(v->win, (Rect){P.x, y + 36, P.w, 26}, t, TH_TEXT, 17, FONT_UI_BOLD);
    int mh = text_wrap(v->win, v->done_msg, P.x + 40, y + 70, P.w - 80, TH_TEXT_DIM, TH_FONT_SMALL + 1);
    int by = y + 80 + mh;
    if (v->done_ok) {
        int w1 = text_w(v, tr("Open site"), TH_FONT_UI, FONT_UI_BOLD) + 40, w2 = text_w(v, tr("Open folder"), TH_FONT_UI, FONT_UI) + 40;
        int bx = cx - (w1 + w2 + 10) / 2;
        v->done_open = (Rect){bx, by, w1, 38};
        button(v, v->done_open, "Open site", 1);
        if (v->done_folder[0]) { v->done_folder_btn = (Rect){bx + w1 + 10, by, w2, 38}; button(v, v->done_folder_btn, "Open folder", 0); }
    } else if (v->req.tpl == TPL_WORDPRESS) {            // senza rete o con wordpress.org irraggiungibile: a mano
        int w = text_w(v, tr("Download WordPress"), TH_FONT_UI, FONT_UI) + 40;
        v->done_link = (Rect){cx - w / 2, by, w, 38};
        button(v, v->done_link, "Download WordPress", 0);
    }
}

static void draw_wizard(SitesView* v, int W, int H) {
    PlatformWindow* win = v->win;
    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 170));
    int pw = SV_MIN(760, W - 40), ph = SV_MIN(610, H - 40);
    Rect P = { (W - pw) / 2, (H - ph) / 2, pw, ph };
    v->wiz_panel = P;
    ui_round_box(win, P, TH_SURFACE, TH_BORDER_STRONG, 12);
    platform_draw_text_ex(win, tr("New site"), -1, (Point){P.x + 24, P.y + 18}, TH_TEXT, 17, FONT_UI_BOLD);
    v->wiz_close = (Rect){P.x + P.w - 44, P.y + 12, 30, 30};
    if (in_rect(v->wiz_close, v->mx, v->my)) platform_fill_rect_rounded(win, v->wiz_close, TH_HOVER, 6);
    ui_icon_cross(win, v->wiz_close.x + 15, v->wiz_close.y + 15, 10, TH_TEXT_MUTED);
    LineEdit* all[5] = { v->le_name, v->le_web, v->le_folder, v->le_port, v->le_cmd };
    for (int i = 0; i < 5; i++) all[i]->base.visible = false;
    draw_steps(v, P);
    v->btn_back = v->btn_next = v->done_close = (Rect){0, 0, 0, 0};
    memset(v->tpl_rect, 0, sizeof(v->tpl_rect));
    if (v->done) {
        draw_done(v, P);
        int w = text_w(v, tr("Close"), TH_FONT_UI, FONT_UI) + 36;
        v->done_close = (Rect){P.x + P.w - 24 - w, P.y + P.h - 58, w, 36};
        button(v, v->done_close, "Close", 0);
        if (!v->done_ok) { v->btn_back = (Rect){P.x + 24, P.y + P.h - 58, 90, 36}; button(v, v->btn_back, "Back", 0); }
        return;
    }
    if (v->step == 0) draw_step1(v, P);
    else if (v->step == 1) draw_step2(v, P);
    else draw_step3(v, P);
    if (v->wiz_err[0]) ui_text_clipped(win, v->wiz_err, P.x + 24, P.y + P.h - 86, P.w - 48, TH_ERROR, TH_FONT_SMALL + 1, FONT_UI);
    const char* next = v->step == 2 ? "Create site" : "Next";
    int nw = text_w(v, next, TH_FONT_UI, FONT_UI_BOLD) + 40;
    v->btn_next = (Rect){P.x + P.w - 24 - nw, P.y + P.h - 58, nw, 36};
    button(v, v->btn_next, next, 1);
    if (v->step > 0) { v->btn_back = (Rect){P.x + 24, P.y + P.h - 58, 90, 36}; button(v, v->btn_back, "Back", 0); }
}

// ── strumenti di sviluppo: cosa c'è, cosa manca e dove prenderlo ──

#ifdef _WIN32
static const char* const ADD_PHP[3] = { "8.5", "8.4", "8.3" };   // da destra verso sinistra

// la versione c'è già: in php\<v> (menu dei siti) o come PHP principale ("8.4.28")
static bool has_php_version(const SitesView* v, const char* pv) {
    for (int i = 0; i < v->nphp; i++) if (!strcmp(v->php[i], pv)) return true;
    size_t l = strlen(pv);
    const char* m = v->tver[DT_PHP];
    return v->tfound[DT_PHP] && !strncmp(m, pv, l) && (m[l] == '.' || m[l] == '\0');
}
#endif

static void draw_tools(SitesView* v, int W, int H) {
    PlatformWindow* win = v->win;
    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 170));
    int pw = SV_MIN(720, W - 40), ph = SV_MIN(560, H - 40);
    Rect P = { (W - pw) / 2, (H - ph) / 2, pw, ph };
    v->tools_panel = P;
    ui_round_box(win, P, TH_SURFACE, TH_BORDER_STRONG, 12);
    platform_draw_text_ex(win, tr("Development tools"), -1, (Point){P.x + 24, P.y + 18}, TH_TEXT, 17, FONT_UI_BOLD);
    ui_text_clipped(win, tr("What SegVault found on this computer, and where to get what is missing."), P.x + 24, P.y + 46, P.w - 80,
                    TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI);
    v->tools_close = (Rect){P.x + P.w - 44, P.y + 12, 30, 30};
    if (in_rect(v->tools_close, v->mx, v->my)) platform_fill_rect_rounded(win, v->tools_close, TH_HOVER, 6);
    ui_icon_cross(win, v->tools_close.x + 15, v->tools_close.y + 15, 10, TH_TEXT_MUTED);
    memset(v->t_link, 0, sizeof(v->t_link));
    memset(v->t_cmd, 0, sizeof(v->t_cmd));
    memset(v->x_link, 0, sizeof(v->x_link));
    v->t_get_php = (Rect){0, 0, 0, 0};
    memset(v->t_add_php, 0, sizeof(v->t_add_php));
    int rh = SV_MIN(64, (P.h - 210) / DT_COUNT), y = P.y + 78;
    for (int i = 0; i < DT_COUNT; i++, y += rh) {
        const DevTool* t = devtools_get((DevToolId)i);
        Rect row = { P.x + 16, y, P.w - 32, rh - 6 };
        if (in_rect(row, v->mx, v->my)) platform_fill_rect_rounded(win, row, TH_HOVER, 8);
        int ty = row.y + (rh - 6) / 2 - 18;
        platform_draw_text_ex(win, t->name, -1, (Point){row.x + 12, ty}, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
        int cx = row.x + 12 + text_w(v, t->name, TH_FONT_UI, FONT_UI_BOLD) + 10;
        if (!v->probed) chip(v, &cx, ty - 1, "\xe2\x80\xa6", TH_TEXT_FAINT, TH_SURFACE_2);
        else if (v->tfound[i]) chip(v, &cx, ty - 1, v->tver[i][0] ? v->tver[i] : tr("Found"), TH_SUCCESS, ui_alpha(TH_SUCCESS, 40));
        else chip(v, &cx, ty - 1, tr("Not found"), TH_WARNING, ui_alpha(TH_WARNING, 40));
        // bottoni a destra, da destra verso sinistra
        int bx = row.x + row.w - 8;
        const char* lb = "Download page";
        int bw = text_w(v, tr(lb), TH_FONT_SMALL + 1, FONT_UI) + 24;
        bx -= bw;
        v->t_link[i] = (Rect){bx, row.y + (rh - 6 - 28) / 2, bw, 28};
        button(v, v->t_link[i], lb, v->probed && !v->tfound[i] ? 0 : 3);
#ifdef _WIN32
        if (i == DT_PHP && v->probed && !v->tfound[i]) {   // su Windows lo si scarica e lo si mette accanto all'eseguibile
            lb = "Download PHP now";
            bw = text_w(v, tr(lb), TH_FONT_SMALL + 1, FONT_UI_BOLD) + 24;
            bx -= bw + 8;
            v->t_get_php = (Rect){bx, row.y + (rh - 6 - 28) / 2, bw, 28};
            button(v, v->t_get_php, lb, 1);
        } else if (i == DT_PHP && v->probed) {          // altre versioni in php\<v>, per il menu PHP di ogni sito
            for (int k = 0; k < 3; k++) {
                const char* pv = ADD_PHP[k];
                if (has_php_version(v, pv)) continue;
                char l[24];
                snprintf(l, sizeof(l), "+ PHP %s", pv);
                bw = text_w(v, l, TH_FONT_SMALL + 1, FONT_UI) + 20;
                bx -= bw + 6;
                v->t_add_php[k] = (Rect){bx, row.y + (rh - 6 - 28) / 2, bw, 28};
                button(v, v->t_add_php[k], l, 0);
            }
        }
#else
        if (v->probed && !v->tfound[i] && v->tcmd[i][0]) {  // il comando del gestore di pacchetti, da incollare in un terminale
            lb = "Copy install command";
            bw = text_w(v, tr(lb), TH_FONT_SMALL + 1, FONT_UI) + 24;
            bx -= bw + 8;
            v->t_cmd[i] = (Rect){bx, row.y + (rh - 6 - 28) / 2, bw, 28};
            button(v, v->t_cmd[i], lb, 0);
        }
#endif
        ui_text_clipped(win, tr(t->what), row.x + 12, ty + 22, SV_MAX(40, bx - row.x - 24), TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
    }
    // altre pagine utili: pacchetti completi e WordPress da installare a mano
    y += 6;
    platform_draw_text_ex(win, tr("Also useful:"), -1, (Point){P.x + 28, y}, TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI);
    int lx = P.x + 28 + text_w(v, tr("Also useful:"), TH_FONT_SMALL + 1, FONT_UI) + 14;
    for (int k = 0; k < 3; k++) {
        int lw = text_w(v, X_NAME[k], TH_FONT_SMALL + 1, FONT_UI);
        v->x_link[k] = (Rect){lx - 4, y - 4, lw + 8, 24};
        bool h = in_rect(v->x_link[k], v->mx, v->my);
        platform_draw_text_ex(win, X_NAME[k], -1, (Point){lx, y}, h ? TH_ACCENT_HOVER : TH_ACCENT_TEXT, TH_FONT_SMALL + 1, FONT_UI);
        if (h) platform_fill_rect(win, (Rect){lx, y + platform_text_height(win, TH_FONT_SMALL + 1, FONT_UI) + 1, lw, 1}, TH_ACCENT_HOVER);
        lx += lw + 18;
    }
    if (v->tools_msg[0])
        ui_text_clipped(win, v->tools_msg, P.x + 24, P.y + P.h - 86, P.w - 48, v->tools_err ? TH_ERROR : TH_SUCCESS, TH_FONT_SMALL + 1, FONT_UI);
    int w = text_w(v, tr("Close"), TH_FONT_UI, FONT_UI) + 36;
    v->tools_done = (Rect){P.x + P.w - 24 - w, P.y + P.h - 58, w, 36};
    button(v, v->tools_done, "Close", 0);
    w = text_w(v, tr("Check again"), TH_FONT_UI, FONT_UI) + 36;
    v->tools_recheck = (Rect){P.x + 24, P.y + P.h - 58, w, 36};
    button(v, v->tools_recheck, "Check again", 0);
}

void sites_view_draw_overlay(SitesView* v, int W, int H) {
    if (!v) return;
    draw_menu(v, W, H);
    if (v->wiz) draw_wizard(v, W, H);
    if (v->tools) draw_tools(v, W, H);
}

bool sites_view_modal(const SitesView* v) { return v && (v->wiz || v->tools || v->menu != MENU_NONE); }

// ── eventi ──────────────────────────────────────────────────────

static SitesAction act(SitesActionKind k, const char* arg) {
    SitesAction a = { k, "" };
    if (arg) snprintf(a.arg, sizeof(a.arg), "%s", arg);
    return a;
}

static SitesAction tools_open(SitesView* v) {
    v->tools = true;
    v->menu = MENU_NONE;
    PkgManager pm = devtools_local_pkg_manager();
    for (int i = 0; i < DT_COUNT; i++)
        if (!devtools_install_cmd((DevToolId)i, pm, v->tcmd[i], sizeof(v->tcmd[i]))) v->tcmd[i][0] = '\0';
    if (v->probed) return act(SA_REDRAW, NULL);
    v->pend = PEND_PROBE;                                 // la prima volta si guarda subito cosa c'è
    return act(SA_APPLY, NULL);
}

static SitesAction tools_event(SitesView* v, sEvent* evt) {
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) { v->tools = false; return act(SA_REDRAW, NULL); }
    if (evt->type != EVT_MOUSE_DOWN) return act(evt->type == EVT_MOUSE_MOVE ? SA_REDRAW : SA_NONE, NULL);
    if (evt->mouse_button != SV_MOUSE_LEFT) return act(SA_NONE, NULL);
    int x = evt->mouse_x, y = evt->mouse_y;
    if (!in_rect(v->tools_panel, x, y) || in_rect(v->tools_close, x, y) || in_rect(v->tools_done, x, y)) {
        v->tools = false; return act(SA_REDRAW, NULL);
    }
    if (in_rect(v->tools_recheck, x, y)) { v->pend = PEND_PROBE; return act(SA_APPLY, NULL); }
    if (in_rect(v->t_get_php, x, y)) { v->get_ver[0] = '\0'; v->pend = PEND_GET_PHP; return act(SA_APPLY, NULL); }
#ifdef _WIN32
    for (int k = 0; k < 3; k++)
        if (in_rect(v->t_add_php[k], x, y)) {
            snprintf(v->get_ver, sizeof(v->get_ver), "%s", ADD_PHP[k]);
            snprintf(v->tools_msg, sizeof(v->tools_msg), tr("Downloading PHP %s and checking its SHA-256..."), ADD_PHP[k]);
            v->tools_err = false;
            v->pend = PEND_GET_PHP;
            return act(SA_APPLY, NULL);
        }
#endif
    for (int i = 0; i < DT_COUNT; i++) {
        if (in_rect(v->t_link[i], x, y)) return act(SA_OPEN_LINK, devtools_url((DevToolId)i));
        if (in_rect(v->t_cmd[i], x, y)) {
            snprintf(v->tools_msg, sizeof(v->tools_msg), tr("Copied: paste it into a terminal (%.200s)"), v->tcmd[i]);
            v->tools_err = false;
            return act(SA_COPY, v->tcmd[i]);
        }
    }
    for (int k = 0; k < 3; k++)
        if (in_rect(v->x_link[k], x, y)) return act(SA_OPEN_LINK, X_URL[k]);
    return act(SA_REDRAW, NULL);
}

static SitesAction wiz_next(SitesView* v) {
    if (!step_ok(v)) return act(SA_REDRAW, NULL);
    if (v->step < 2) {
        v->step++;
        if (v->step == 1) { LineEdit* f[6]; focus_only(v, wiz_fields(v, f)); }
        else focus_only(v, NULL);
        return act(SA_REDRAW, NULL);
    }
    wiz_prepare(v);
    return act(SA_APPLY, NULL);
}

static SitesAction wiz_event(SitesView* v, sEvent* evt) {
    LineEdit* f = focused(v);
    if (evt->type == EVT_KEY_DOWN) {
        if (evt->key == KEY_ESCAPE) { v->wiz = false; focus_only(v, NULL); return act(SA_REDRAW, NULL); }
        if (evt->key == KEY_ENTER) {
            if (v->done) { v->wiz = false; return act(SA_REDRAW, NULL); }
            return wiz_next(v);
        }
        if (evt->key == KEY_TAB && v->step == 1) {
            LineEdit* fl[6];
            wiz_fields(v, fl);
            int n = 0, at = 0;
            while (fl[n]) { if (fl[n] == f) at = n; n++; }
            focus_only(v, fl[(at + ((evt->modifiers & SV_MOD_SHIFT) ? n - 1 : 1)) % n]);
            return act(SA_REDRAW, NULL);
        }
        if (f) widget_handle_event((Widget*)f, evt);
        return act(SA_REDRAW, NULL);
    }
    if (evt->type == EVT_CHAR) {
        if (f == v->le_name) {                           // il nome si scrive già nella forma giusta
            uint32_t c = evt->character;
            if (c >= 'A' && c <= 'Z') evt->character = c - 'A' + 'a';
            else if (c == ' ' || c == '_' || c == '.') evt->character = '-';
        }
        if (f == v->le_port && (evt->character < '0' || evt->character > '9')) return act(SA_NONE, NULL);
        if (f) widget_handle_event((Widget*)f, evt);
        return act(SA_REDRAW, NULL);
    }
    if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_UP) {
        if (f) widget_handle_event((Widget*)f, evt);
        return act(SA_REDRAW, NULL);
    }
    if (evt->type != EVT_MOUSE_DOWN || evt->mouse_button != SV_MOUSE_LEFT) return act(SA_NONE, NULL);
    int x = evt->mouse_x, y = evt->mouse_y;
    if (!in_rect(v->wiz_panel, x, y)) return act(SA_NONE, NULL);   // un clic fuori non chiude: si perderebbe quanto scritto
    if (in_rect(v->wiz_close, x, y) || in_rect(v->done_close, x, y)) {
        v->wiz = false; focus_only(v, NULL); return act(SA_REDRAW, NULL);
    }
    if (v->done) {
        if (in_rect(v->done_open, x, y)) { v->wiz = false; return act(SA_OPEN_URL, v->done_url); }
        if (in_rect(v->done_folder_btn, x, y)) return act(SA_OPEN_FOLDER, v->done_folder);
        if (in_rect(v->done_link, x, y)) return act(SA_OPEN_LINK, "https://wordpress.org/download/");
        if (in_rect(v->btn_back, x, y)) { v->done = false; v->step = 1; return act(SA_REDRAW, NULL); }
        return act(SA_NONE, NULL);
    }
    if (v->step == 1 && tpl_web(v->tpl) && in_rect(v->browse_web, x, y)) {
        folder_pick_start(v->win, v->le_web, tr("Choose the web folder"));
        return act(SA_REDRAW, NULL);
    }
    if (v->step == 1 && v->tpl == TPL_EXISTING && in_rect(v->browse_folder, x, y)) {
        folder_pick_start(v->win, v->le_folder, tr("Choose the project folder"));
        return act(SA_REDRAW, NULL);
    }
    LineEdit* all[5] = { v->le_name, v->le_web, v->le_folder, v->le_port, v->le_cmd };
    for (int i = 0; i < 5; i++)
        if (all[i]->base.visible && widget_contains_point((Widget*)all[i], x, y)) {
            focus_only(v, all[i]);
            widget_handle_event((Widget*)all[i], evt);
            return act(SA_REDRAW, NULL);
        }
    for (int i = 0; i < NTPL && v->step == 0; i++)
        if (in_rect(v->tpl_rect[i], x, y)) {
            if (!tpl_enabled(v, i)) return act(SA_OPEN_LINK, devtools_url(tpl_node(i) ? DT_NODE : DT_COMPOSER));
            if (tpl_node(i) && i != v->tpl) line_edit_set_text(v->le_port, i == TPL_NEXTJS ? "3000" : "5173");
            v->tpl = i; v->wiz_err[0] = '\0'; return act(SA_REDRAW, NULL);
        }
    for (int i = 0; i <= v->nphp && v->step == 1; i++)
        if (in_rect(v->php_chip[i], x, y)) { v->php_sel = i - 1; return act(SA_REDRAW, NULL); }
    if (in_rect(v->db_box, x, y)) { v->make_db = !v->make_db; return act(SA_REDRAW, NULL); }
    if (in_rect(v->btn_back, x, y)) { v->step--; v->wiz_err[0] = '\0'; focus_only(v, NULL); return act(SA_REDRAW, NULL); }
    if (in_rect(v->btn_next, x, y)) return wiz_next(v);
    focus_only(v, NULL);
    return act(SA_REDRAW, NULL);
}

static SitesAction menu_event(SitesView* v, sEvent* evt) {
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_ESCAPE) { v->menu = MENU_NONE; return act(SA_REDRAW, NULL); }
    if (evt->type != EVT_MOUSE_DOWN) return act(evt->type == EVT_MOUSE_MOVE ? SA_REDRAW : SA_NONE, NULL);
    int x = evt->mouse_x, y = evt->mouse_y;
    int site = v->menu_site;
    v->menu = MENU_NONE;
    if (site < 0 || site >= v->n) return act(SA_REDRAW, NULL);
    const SiteInfo* s = &v->sites[site];
    for (int i = 0; i < v->menu_n; i++) {
        if (!in_rect(v->menu_item[i], x, y)) continue;
        int id = v->menu_id[i];
        if (id == MI_COPY_URL) { char u[200]; site_url(v, s, false, u, sizeof(u)); return act(SA_COPY, u); }
        if (id == MI_COPY_PW) {
            char pw[200];
            if (!env_password(s, pw, sizeof(pw))) { snprintf(v->status, sizeof(v->status), tr("No DB_PASSWORD in %.250s/.env"), s->target); v->status_err = true; return act(SA_REDRAW, NULL); }
            return act(SA_COPY, pw);
        }
        if (id == MI_EDITOR) {
            if (!devtools_open_in_editor(s->target)) { snprintf(v->status, sizeof(v->status), "%s", tr("VS Code could not be started")); v->status_err = true; }
            return act(SA_REDRAW, NULL);
        }
        v->p_site = *s;
        if (id == MI_SHARE) {
            char cf[1024];
            if (v->cf_thread) {                          // un download alla volta; dal suo sito lo si annulla
                if (!strcmp(v->cf_site, s->name)) {
                    atomic_store(&v->cf_cancel, 1);
                    snprintf(v->status, sizeof(v->status), "%s", tr("Cancelling\xe2\x80\xa6"));
                } else snprintf(v->status, sizeof(v->status), tr("cloudflared is still downloading for %.60s"), v->cf_site);
                v->status_err = false;
                return act(SA_REDRAW, NULL);
            }
            if (strcmp(v->share_site, s->name) && !sv_cloudflared_find(cf, sizeof(cf))) {   // prima volta: lo scarica l'app
                snprintf(v->cf_site, sizeof(v->cf_site), "%s", s->name);
                atomic_store(&v->cf_cancel, 0);
                atomic_store(&v->cf_done, 0);
                v->cf_thread = platform_thread_start(cf_worker, v);
                snprintf(v->status, sizeof(v->status), "%s", v->cf_thread
                         ? tr("Downloading cloudflared for the tunnel (about 40 MB, only the first time); the site menu cancels it")
                         : tr("Cannot start the download"));
                v->status_err = !v->cf_thread;
                return act(SA_REDRAW, NULL);
            }
            return act(SA_SHARE, strcmp(v->share_site, s->name) ? s->name : "");
        }
        if (id == MI_REMOVE) { v->pend = PEND_REMOVE; return act(SA_APPLY, NULL); }
        if (id == MI_HOSTS) { v->pend = PEND_HOSTS; return act(SA_APPLY, NULL); }
        if (id >= MI_PHP_DEFAULT) {
            int k = id - MI_PHP_DEFAULT - 1;
            snprintf(v->p_php, sizeof(v->p_php), "%s", k >= 0 && k < v->nphp ? v->php[k] : "");
            v->pend = PEND_SET_PHP;
            return act(SA_APPLY, NULL);
        }
    }
    return act(SA_REDRAW, NULL);
}

SitesAction sites_view_event(SitesView* v, sEvent* evt) {
    if (!v) return act(SA_NONE, NULL);
    if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_UP) { v->mx = evt->mouse_x; v->my = evt->mouse_y; }
    if (v->tools) return tools_event(v, evt);
    if (v->wiz) return wiz_event(v, evt);
    if (v->menu != MENU_NONE) return menu_event(v, evt);
    if (evt->type == EVT_MOUSE_MOVE) return act(SA_REDRAW, NULL);
    if (evt->type == EVT_MOUSE_WHEEL && in_rect(v->area, evt->mouse_x, evt->mouse_y)) {
        v->scroll = SV_MAX(0, v->scroll - evt->wheel_delta * 48);
        return act(SA_REDRAW, NULL);
    }
    if (evt->type != EVT_MOUSE_DOWN || evt->mouse_button != SV_MOUSE_LEFT) return act(SA_NONE, NULL);
    int x = evt->mouse_x, y = evt->mouse_y;
    if (in_rect(v->new_card, x, y) || in_rect(v->empty_btn, x, y)) { wiz_open(v); return act(SA_REDRAW, NULL); }
    if (in_rect(v->tools_btn, x, y) || in_rect(v->php_banner_btn, x, y)) return tools_open(v);
    if (in_rect(v->import_btn, x, y)) { v->pend = PEND_IMPORT; return act(SA_APPLY, NULL); }
    for (int i = 0; i < v->n; i++) {
        CardHit* h = &v->hits[i];
        const SiteInfo* s = &v->sites[i];
        char u[200];
        v->status[0] = '\0';
        if (in_rect(h->open, x, y)) { site_url(v, s, false, u, sizeof(u)); return act(SA_OPEN_URL, u); }
        if (in_rect(h->https, x, y)) { site_url(v, s, true, u, sizeof(u)); return act(SA_OPEN_URL, u); }
        if (in_rect(h->folder, x, y)) return act(SA_OPEN_FOLDER, s->target);
        if (in_rect(h->req, x, y)) return act(SA_SHOW_REQUESTS, s->name);
        if (in_rect(h->pub, x, y) && v->share_url[0]) {
            snprintf(v->status, sizeof(v->status), tr("%.200s is in the clipboard: anyone with it can open this site"), v->share_url);
            v->status_err = false;
            return act(SA_COPY, v->share_url);
        }
        if (in_rect(h->php, x, y)) { menu_open(v, MENU_PHP, i, h->php); return act(SA_REDRAW, NULL); }
        if (in_rect(h->more, x, y)) { menu_open(v, MENU_MORE, i, h->more); return act(SA_REDRAW, NULL); }
    }
    return act(SA_NONE, NULL);
}

// ── esecuzione (thread della finestra con ui_call: niente widget) ──

// P4.13: i database del vecchio MySQL (acceso, o avviato a parte) in un dump accanto a server.ini, poi importati qui.
// Si saltano i nomi già presenti in SegVault: mai sovrascrivere un database dell'utente.
static void mig_databases(SitesView* v, const MigPlan* p, FILE* report) {
    memset(&v->mig_db, 0, sizeof(v->mig_db));
    v->mig_dberr[0] = '\0';
    char* names[256]; int n = 0;
    QueryResult* r = db_execute("SHOW DATABASES");
    for (int i = 0; r && r->success && i < r->num_rows && n < 256; i++)
        if (!r->rows[i].cells[0].is_null) names[n++] = strdup(r->rows[i].cells[0].value);
    db_result_free(r);
    char dump[1120];
    snprintf(dump, sizeof(dump), "%s.databases.sql", v->ini_path);
    // shortcut: root senza password (come XAMPP e Laragon appena installati); con una password la copia fallisce con il motivo
    if (migrate_pull_databases(p, 0, "root", "", (const char* const*)names, n, dump, report, &v->mig_db, v->mig_dberr, sizeof(v->mig_dberr))) {
        SqlImportOptions o = { .force = true };
        SqlImportProgress pr = { 0 };
        if (!sql_import_file(dump, &o, &pr) && !pr.errors) snprintf(v->mig_dberr, sizeof(v->mig_dberr), "%.250s", pr.error);
        else if (pr.errors) snprintf(v->mig_dberr, sizeof(v->mig_dberr), tr("%lld statements failed, first: %.180s"), pr.errors, pr.error);
        if (report && v->mig_dberr[0]) fprintf(report, "import of %s: %s\n", dump, v->mig_dberr);
    } else if (report) fprintf(report, "databases not copied: %s\n", v->mig_dberr);
    for (int i = 0; i < n; i++) free(names[i]);
}

// U5: questo stesso programma con --hosts-add/--hosts-remove NOME, come amministratore (pkexec / UAC), e la sua attesa
static bool hosts_elevated(const char* name, bool add, char* err, size_t en) {
    const char* op = add ? "--hosts-add" : "--hosts-remove";
#ifdef _WIN32
    char exe[MAX_PATH], par[96];
    if (!GetModuleFileNameA(NULL, exe, sizeof(exe))) { snprintf(err, en, "%s", tr("cannot find the folder of SegVault")); return false; }
    snprintf(par, sizeof(par), "%s %s", op, name);
    SHELLEXECUTEINFOA se = { .cbSize = sizeof(se), .fMask = SEE_MASK_NOCLOSEPROCESS, .lpVerb = "runas", .lpFile = exe, .lpParameters = par, .nShow = SW_HIDE };
    if (!ShellExecuteExA(&se) || !se.hProcess) { snprintf(err, en, "%s", tr("Administrator permission was not given")); return false; }
    WaitForSingleObject(se.hProcess, 60000);
    DWORD rc = 1;
    GetExitCodeProcess(se.hProcess, &rc);
    CloseHandle(se.hProcess);
#else
    char exe[1024];
    ssize_t l = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (l <= 0) { snprintf(err, en, "%s", tr("cannot find the folder of SegVault")); return false; }
    exe[l] = '\0';
    const char* av[] = { "pkexec", exe, op, name, NULL };
    int rc = sites_run_wait(av, NULL, NULL, 300);       // la password si scrive nella finestra di polkit
    if (rc == 126 || rc == 127 || rc == -1) { snprintf(err, en, "%s", tr("Administrator permission was not given (pkexec)")); return false; }
#endif
    if (rc != 0) snprintf(err, en, tr("%.200s could not be changed"), sites_hosts_path());
    return rc == 0;
}

bool sites_view_apply(SitesView* v, char* err, size_t en) {
    memset(&v->applied, 0, sizeof(v->applied));
    err[0] = '\0';
    bool ok = false;
    if (v->pend == PEND_CREATE) {
        char tok[64];
        if (v->req.make_db) {
            if (!sv_random_token(tok, 12)) { snprintf(err, en, tr("cannot get random bytes for the database password")); return false; }
            snprintf(v->p_pw, sizeof(v->p_pw), "%s", tok);
            v->req.db_password = v->p_pw;
        }
        char salts[8 * 64 + 1] = "";
        if (v->req.tpl == TPL_WORDPRESS) {                // chiavi di wp-config.php: 4 x 64 byte casuali in esadecimale
            for (int i = 0; i < 4; i++)
                if (!sv_random_token(salts + i * 128, 64)) { snprintf(err, en, tr("cannot get random bytes for the WordPress keys")); return false; }
            v->req.salts = salts;
        }
        ok = site_create(&v->req, &v->res, err, en);
        memset(salts, 0, sizeof(salts));
        v->req.salts = NULL;
        if (ok) {
            if (tpl_web(v->req.tpl) && strcmp(v->p_web, v->web_dir)) snprintf(v->applied.web_dir, sizeof(v->applied.web_dir), "%s", v->p_web);
            v->applied.php_on = tpl_php(v->req.tpl) && !v->php_on;
            v->applied.mysql_on = v->res.db[0] && !v->mysql_on;
            v->applied.restart = v->res.needs_restart || v->applied.web_dir[0] || v->applied.php_on || v->applied.mysql_on;
        }
        memset(v->p_pw, 0, sizeof(v->p_pw));
    } else if (v->pend == PEND_SET_PHP) {
        ok = site_set_php(v->ini_path, &v->p_site, v->p_php, err, en);
        v->applied.restart = ok && v->p_site.kind != SITE_FOLDER;
    } else if (v->pend == PEND_REMOVE) {
        ok = site_remove(v->ini_path, v->p_site.name, err, en);
        v->applied.restart = ok;
    } else if (v->pend == PEND_IMPORT) {                 // siti per riferimento in server.ini, impostazioni nel php.ini in uso
        MigPlan p;
        v->mig_added = v->mig_skipped = 0;
        v->mig_php = -1;
        if (!migrate_scan(v->mig_root, v->web_dir, v->ini_path, &p, err, en)) return false;
        for (int i = 0; i < p.n; i++) v->mig_skipped += p.sites[i].skip;
        int added = migrate_apply_sites(&p, v->ini_path, err, en);
        char php[1024] = "", ini[1200], perr[256];
        if (v->php_cgi[0]) snprintf(php, sizeof(php), "%s", v->php_cgi);
        else if (!fcgi_find_php_cgi(php, sizeof(php))) php[0] = '\0';
        if (added >= 0 && php[0] && p.nsettings > 0 && fcgi_php_ini(php, true, ini, sizeof(ini))) {
            v->mig_php = migrate_apply_php_ini(&p, ini, perr, sizeof(perr));   // un errore qui non annulla i siti
            if (v->mig_php > 0) v->applied.restart = true;
        }
        char log[1120];
        snprintf(log, sizeof(log), "%s.import.txt", v->ini_path);   // riepilogo completo accanto a server.ini
        FILE* f = fopen(log, "w");
        if (f) migrate_report(&p, f);
        if (added >= 0) mig_databases(v, &p, f);         // un errore qui non annulla i siti
        if (f) fclose(f);
        migrate_free(&p);
        ok = added >= 0;
        v->mig_added = ok ? added : 0;
        if (added > 0) v->applied.restart = true;
    } else if (v->pend == PEND_PROBE) {                  // lanciare --version di cinque programmi: qui, non nel disegno
        for (int i = 0; i < DT_COUNT; i++)
            v->tfound[i] = devtools_probe((DevToolId)i, v->php_cgi[0] ? v->php_cgi : NULL, v->tver[i], sizeof(v->tver[i]));
        v->probed = true;
        ok = true;
    } else if (v->pend == PEND_GET_PHP) {
        char dir[1024];
        if (!devtools_exe_dir(dir, sizeof(dir))) { snprintf(err, en, "%s", tr("cannot find the folder of SegVault")); return false; }
        ok = devtools_get_php(dir, v->get_ver[0] ? v->get_ver : NULL, err, en);
        if (ok && v->get_ver[0]) {                       // una versione in più: compare nel menu PHP dei siti
            if (v->nphp < MAX_PHP) snprintf(v->php[v->nphp++], sizeof(v->php[0]), "%s", v->get_ver);
            v->applied.rescan = true;
        } else if (ok) {
            v->applied.php_on = !v->php_on;
            v->applied.restart = true;
            v->applied.rescan = true;
            v->have_php = true;
            v->tfound[DT_PHP] = devtools_probe(DT_PHP, NULL, v->tver[DT_PHP], sizeof(v->tver[DT_PHP]));
        }
    } else if (v->pend == PEND_HOSTS) {
        ok = hosts_elevated(v->p_site.name, v->p_hosts_add, err, en);
    } else snprintf(err, en, tr("nothing to do"));
    return ok;
}

void sites_view_done(SitesView* v, bool ok, const char* msg) {
    if (!v) return;
    if (v->pend == PEND_CREATE) {
        v->done = true;
        v->done_ok = ok;
        snprintf(v->done_url, sizeof(v->done_url), "http://%s.localhost:%d/", v->p_name, v->port);
        snprintf(v->done_folder, sizeof(v->done_folder), "%s", ok ? v->res.folder : "");
        if (!ok) snprintf(v->done_msg, sizeof(v->done_msg), "%s", msg && msg[0] ? msg : tr("unknown error"));
        else if (v->res.db[0] && v->req.tpl == TPL_WORDPRESS)
            snprintf(v->done_msg, sizeof(v->done_msg), "Database %s created and written to wp-config.php. Open the site to choose the "
                     "title and the administrator: that is the last step of the WordPress installation.", v->res.db);
        else if (v->res.db[0] && v->res.env_written)
            snprintf(v->done_msg, sizeof(v->done_msg), tr("Database %s created; its credentials are in %.250s/.env (the card copies the password)."), v->res.db, v->res.folder);
        else if (v->res.db[0])
            snprintf(v->done_msg, sizeof(v->done_msg), tr("Database %s created. The folder already had a .env: copy the password from the card into it."), v->res.db);
        else snprintf(v->done_msg, sizeof(v->done_msg), "%.399s", v->res.folder[0] ? v->res.folder : v->done_url);
    } else if (v->pend == PEND_IMPORT) {
        if (ok && !v->mig_dberr[0])
            snprintf(v->status, sizeof(v->status), tr("%d sites imported from %s (%d skipped), %d php.ini settings, %d databases (%lld rows); details in %.200s.import.txt"),
                     v->mig_added, migrate_kind_name(v->mig_kind), v->mig_skipped, v->mig_php > 0 ? v->mig_php : 0, v->mig_db.databases, v->mig_db.rows, v->ini_path);
        else if (ok)
            snprintf(v->status, sizeof(v->status), tr("%d sites imported from %s (%d skipped), %d php.ini settings; databases: %.150s (details in %.200s.import.txt)"),
                     v->mig_added, migrate_kind_name(v->mig_kind), v->mig_skipped, v->mig_php > 0 ? v->mig_php : 0, v->mig_dberr, v->ini_path);
        else snprintf(v->status, sizeof(v->status), "%.299s", msg && msg[0] ? msg : tr("The import failed"));
        v->status_err = !ok;
    } else if (v->pend == PEND_PROBE || v->pend == PEND_GET_PHP) {
        if (!ok) snprintf(v->tools_msg, sizeof(v->tools_msg), "%.299s", msg && msg[0] ? msg : tr("The download failed"));
        else if (v->pend == PEND_PROBE) snprintf(v->tools_msg, sizeof(v->tools_msg), "%s", tr("Tools checked"));
        else if (v->get_ver[0]) snprintf(v->tools_msg, sizeof(v->tools_msg), tr("PHP %s downloaded and verified: choose it in the PHP menu of a site"), v->get_ver);
        else snprintf(v->tools_msg, sizeof(v->tools_msg), "%s", tr("PHP downloaded next to SegVault; it is now in use"));
        v->tools_err = !ok;
    } else if (v->pend == PEND_HOSTS) {
        if (!ok) snprintf(v->status, sizeof(v->status), "%.299s", msg && msg[0] ? msg : tr("The hosts file was not changed"));
        else if (v->p_hosts_add) snprintf(v->status, sizeof(v->status), tr("http://%.60s.test:%d/ now opens this site"), v->p_site.name, v->port);
        else snprintf(v->status, sizeof(v->status), tr("%.60s.test removed from the hosts file"), v->p_site.name);
        v->status_err = !ok;
    } else {
        snprintf(v->status, sizeof(v->status), "%s", ok ? (v->pend == PEND_REMOVE ? tr("Removed from the list (the folder is untouched)") : tr("PHP version saved"))
                                                         : (msg && msg[0] ? msg : tr("The change was refused")));
        v->status_err = !ok;
    }
    v->pend = PEND_NONE;
}

void sites_view_applied(const SitesView* v, SitesApplied* out) { *out = v->applied; }

void sites_view_status(SitesView* v, const char* msg, bool err) {
    if (!v) return;
    snprintf(v->status, sizeof(v->status), "%s", msg ? msg : "");
    v->status_err = err;
    if (v->tools && msg && msg[0]) { snprintf(v->tools_msg, sizeof(v->tools_msg), "%.299s", msg); v->tools_err = err; }
}

bool sites_view_tick(SitesView* v, uint64_t now_ms) {
    if (!v) return false;
    if (v->cf_thread && atomic_load(&v->cf_done)) {
        platform_thread_join(v->cf_thread);
        v->cf_thread = NULL;
        if (v->cf_ok) snprintf(v->cf_ready, sizeof(v->cf_ready), "%s", v->cf_site);   // il pannello apre il tunnel
        else if (atomic_load(&v->cf_cancel)) snprintf(v->status, sizeof(v->status), "%s", tr("Download cancelled"));
        else snprintf(v->status, sizeof(v->status), "%.299s", v->cf_err[0] ? v->cf_err : tr("The download failed"));
        v->status_err = !v->cf_ok && !atomic_load(&v->cf_cancel);
        return true;
    }
    int a = folder_pick_poll(v->le_web), b = folder_pick_poll(v->le_folder);
    if (a < 0 || b < 0) snprintf(v->wiz_err, sizeof(v->wiz_err), "%s", tr("No folder dialog on this system (install zenity or kdialog): type the path"));
    if (a || b) return true;
    LineEdit* f = v->wiz ? focused(v) : NULL;
    return f && line_edit_tick(f, now_ms);
}

SitesAction sites_view_command(SitesView* v, SitesCommand c) {
    if (!v) return act(SA_NONE, NULL);
    v->menu = MENU_NONE;
    switch (c) {
    case SVC_NEW_SITE: v->tools = false; wiz_open(v); return act(SA_REDRAW, NULL);
    case SVC_IMPORT:   v->tools = false; v->wiz = false; v->pend = PEND_IMPORT; return act(SA_APPLY, NULL);
    case SVC_TOOLS:    v->wiz = false; return tools_open(v);
    case SVC_GET_PHP:
        v->wiz = false;
        tools_open(v);                                    // l'esito si legge nel pannello degli strumenti
        v->get_ver[0] = '\0';
        v->pend = PEND_GET_PHP;
        return act(SA_APPLY, NULL);
    case SVC_RECHECK:  v->wiz = false; tools_open(v); v->pend = PEND_PROBE; return act(SA_APPLY, NULL);
    }
    return act(SA_NONE, NULL);
}

bool sites_view_take_share(SitesView* v, char* site, size_t n) {
    if (!v || !v->cf_ready[0]) return false;
    snprintf(site, n, "%s", v->cf_ready);
    v->cf_ready[0] = '\0';
    return true;
}

bool sites_view_share(SitesView* v, const char* site, const char* url) {
    if (!v || (!strcmp(v->share_site, site) && !strcmp(v->share_url, url))) return false;
    snprintf(v->share_site, sizeof(v->share_site), "%s", site);
    snprintf(v->share_url, sizeof(v->share_url), "%s", url);
    return true;
}
