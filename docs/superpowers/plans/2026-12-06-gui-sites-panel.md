# Pannello dei siti nella GUI — piano di implementazione

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** una scheda Sites nel pannello Server della GUI con una scheda per sito e una procedura New site (modelli offline), più il sito di ogni richiesta nel registro.

**Architecture:** la logica (elenco, creazione, versione di PHP, rimozione, riscrittura atomica di `server.ini`) in un modulo senza grafica `src/app/sites.c` con i suoi test; la grafica in `src/widgets/sites_view.c`, chiamata da `server_view.c` come terza scheda; le operazioni lente (file, database) passano dalla finestra con `ui_call`.

**Tech Stack:** C11, toolkit della GUI del progetto (`platform.h`, `theme.h`, `ui_*`), motore via `db_api.h`, test con `tests/harness.h`.

**Spec:** `docs/superpowers/specs/2026-12-06-gui-sites-panel-design.md`

## Global Constraints

- Mai cancellare file o cartelle dell'utente; "Remove" tocca solo righe di `server.ini`.
- Nessun traffico verso l'esterno; nessuna password del database in chiaro nelle schede o nel registro.
- Testi della GUI in inglese (come il resto); commenti del codice in italiano (come il resto).
- Scritture di file atomiche (`sv_fclose_replace` di `src/platform_compat.h`); `server.ini` conserva le righe che non si toccano.
- Mai `%zu` (MinGW della CI); nessun file oltre 3 000 righe né funzione oltre 300 (`make check-sizes`).
- Commit senza trailer Co-Authored-By; nessun push.
- Test sempre dentro `systemd-run --user --scope -q -p MemoryMax=8G -p TasksMax=1024`.

## Review Focus

1. Nome già usato (cartella esistente o riga di `server.ini`, anche con maiuscole diverse): la creazione si rifiuta senza toccare niente. → test in Task 1.
2. Database già esistente o utente già esistente: la creazione fallisce e toglie la cartella e i file appena creati. → test in Task 1.
3. `.env` già presente nella cartella (modello Existing folder): non si sovrascrive, i valori tornano nel risultato da copiare. → test in Task 1.
4. Cartella web non impostata o non esistente: la procedura la crea (anche le cartelle intermedie) o dice perché non può. → test in Task 1.
5. `server.ini` con righe sconosciute, commenti e CRLF: dopo set_php / remove / create restano identiche. → test in Task 1.

---

### Task 1: modello dei siti (`src/app/sites.c`)

**Files:**
- Create: `src/app/sites.h`, `src/app/sites.c`, `tests/test_sites.c`
- Modify: `Makefile` (sorgente nella libreria/GUI come gli altri di `src/app/`, target `test_sites`, aggiunto a `test`)

**Interfaces:**
- Produces:
```c
typedef enum { SITE_FOLDER, SITE_NAMED_FOLDER, SITE_PROXY } SiteKind;
typedef enum { PHP_FROM_DEFAULT, PHP_FROM_FILE, PHP_FROM_INI } PhpFrom;
typedef struct {
    char name[64]; SiteKind kind; char target[1024];   // cartella, oppure http://host:porta
    char php[24]; PhpFrom php_from; char db[64];       // db = DB_DATABASE del .env, "" se assente
    bool has_public; bool has_env; char proc[512];     // proc = site_proc.NOME
} SiteInfo;
int  sites_list(const char* web_dir, const char* ini_path, SiteInfo** out);   // n, -1 errore; ordinati per nome
void sites_free(SiteInfo* v);
bool site_name_ok(const char* name);                    // [a-z0-9-], 1..63, non inizia/finisce con '-'
typedef enum { TPL_STATIC, TPL_PHP, TPL_EXISTING, TPL_DEVSERVER } SiteTemplate;
typedef struct {
    SiteTemplate tpl; const char* name; const char* web_dir; const char* ini_path;
    const char* folder;   // TPL_EXISTING
    int port; const char* command;                      // TPL_DEVSERVER (command può essere NULL)
    const char* php;      // "" = predefinita
    bool make_db; const char* db_password; int mysql_port;
} SiteRequest;
typedef struct { char folder[1024]; char db[64]; char db_user[64]; bool env_written; bool needs_restart; } SiteResult;
bool site_create(const SiteRequest* rq, SiteResult* res, char* err, size_t en);
bool site_set_php(const char* ini_path, const SiteInfo* s, const char* version, char* err, size_t en);  // "" = togli
bool site_remove(const char* ini_path, const char* name, char* err, size_t en);  // solo siti di server.ini
// righe KEY=VALUE di un file ini: value NULL = togli la riga; le altre righe restano com'erano
bool ini_set_keys(const char* path, const char* const* keys, const char* const* values, int n, char* err, size_t en);
```

- [ ] **Step 1: Scrivi i test che falliscono** in `tests/test_sites.c` (cartella temporanea con `test_enter_tmpdir()`, motore con `db_init`):
  - `list_folders_and_ini`: cartelle `www/blog` (con `.php-version` = `8.3`, `.env` con `DB_DATABASE=blogdb`), `www/app/public`, `www/.hidden`, `www/bad name`; `server.ini` con `site.shop=http://127.0.0.1:5173`, `site.ext=/tmp/x`, `site_php.ext=8.2`, `site_proc.shop=npm run dev`, un commento e una riga `foo=bar`. Attesi 4 siti ordinati: `app` (has_public), `blog` (php `8.3` FILE, db `blogdb`), `ext` (NAMED_FOLDER, php `8.2` INI), `shop` (PROXY, proc `npm run dev`).
  - `name_rules`: `site_name_ok("blog")`, `("my-app")`, `("a1")` veri; `("")`, `("-x")`, `("x-")`, `("Blog")`, `("a_b")`, `("a.b")`, 64 caratteri falsi.
  - `create_static` / `create_php`: `www/NOME/index.html` (contiene il nome) / `index.php`; `res.needs_restart == false`.
  - `create_php_with_db`: `make_db`, password `"pw-123456789012"`, porta 3306 → database e utente `NOME` esistono (`db_list_databases`, `db_user_grant(NOME, NOME, "*") == DB_PRIV_ALL`), `.env` con le sei righe `DB_CONNECTION=mysql`, `DB_HOST=127.0.0.1`, `DB_PORT=3306`, `DB_DATABASE=NOME`, `DB_USERNAME=NOME`, `DB_PASSWORD=pw-123456789012`.
  - `create_existing` / `create_devserver`: righe `site.NOME=CARTELLA` / `site.NOME=http://127.0.0.1:5173` e `site_proc.NOME=npm run dev` aggiunte, altre righe identiche (anche CRLF), `res.needs_restart == true`.
  - Review Focus 1-5: nome già usato da `www/Blog` → errore, niente creato; `CREATE DATABASE x` fatto prima → errore e `www/x` non esiste dopo; `.env` già presente in una Existing folder → non toccato, `env_written == false`; `web_dir` = `a/b/c` inesistente → creata; `server.ini` con commento, `foo=bar` e CRLF identico dopo set_php e remove.
  - `set_php_and_remove`: su `blog` (cartella) scrive / toglie `.php-version`; su `ext` (ini) scrive / toglie `site_php.ext`; `site_remove("ext")` toglie `site.ext` e `site_php.ext`; `site_remove("blog")` fallisce (non è di `server.ini`).

- [ ] **Step 2: Esegui e verifica che fallisca**
  Run: `make test_sites` → errore di compilazione (sites.h mancante).

- [ ] **Step 3: Implementa** `src/app/sites.c` con le firme sopra. Elenco: le regole del server per le cartelle (`site_label` di `src/server/web.c`: alfanumerici, `-`, `_`, 1-63; nascoste escluse); nomi confrontati senza distinguere maiuscole. Creazione: prima tutti i controlli, poi le azioni registrate in un elenco per l'annullamento (cartella creata, file scritti, righe aggiunte, database / utente creati: `DROP DATABASE`, `db_user_drop`). Database con `db_execute("CREATE DATABASE `NOME`")`, `db_user_create`, `db_grant(NOME, DB_PRIV_ALL, NOME, NULL, false, ...)`. Il nome del database = nome del sito con `-` → `_`.

- [ ] **Step 4: Esegui** `make test_sites && systemd-run … ./test_sites` → `OK: N/N sites checks passed`.

- [ ] **Step 5: Commit** `git add src/app/sites.* tests/test_sites.c Makefile && git commit -m "Sites: model for the GUI sites panel (list, create from offline templates with optional database, PHP version, remove) in src/app/sites.c with tests"`.

### Task 2: sito della richiesta nel registro

**Files:**
- Modify: `src/server/server.h` (`SvLogEntry` + `char site[48];`), `src/server/server.c` (`log_entry`), `src/server/server_int.h`, chiamate HTTP in `src/server/web.c` / `server.c`
- Test: `tests/test_web.c`

**Interfaces:**
- Produces: `SvLogEntry.site` = nome del sito della richiesta HTTP (`rq->site`, o la cartella automatica), `""` per API, MySQL, posta. `void log_entry_site(SvServer* s, const char* site, …stessi parametri di log_entry…)`; `log_entry` resta e passa `""`.

- [ ] **Step 1: Test che fallisce** in `tests/test_web.c`: richiesta con `Host: blog.localhost` a un server con la cartella `blog` → `sv_server_recent` ha una voce con `site` = `"blog"`; `/api/v1/health` → `site` = `""`.
- [ ] **Step 2:** `make test_web` → errore di compilazione (campo mancante).
- [ ] **Step 3:** aggiungi il campo e `log_entry_site`; la registrazione delle richieste HTTP passa il sito.
- [ ] **Step 4:** `test_web` e `test_server` verdi.
- [ ] **Step 5: Commit** `"Server log: each HTTP request records its site (SvLogEntry.site)"`.

### Task 3: scheda Sites e procedura New site (`src/widgets/sites_view.c`)

**Files:**
- Create: `src/widgets/sites_view.h`, `src/widgets/sites_view.c`
- Modify: `src/widgets/server_view.c` (terza scheda, predefinita; filtro del registro per sito; `web_load` legge `site_proc.NOME`; `web_save` usa `ini_set_keys`), `src/widgets/server_view.h` (nuove `ViewAction`), `src/widgets/window.c` (esegue la creazione con `ui_call`), `Makefile`

**Interfaces:**
- Consumes: Task 1 (`sites_list`, `site_create`, `site_set_php`, `site_remove`, `site_name_ok`), Task 2 (`SvLogEntry.site`), `fcgi_find_php_versions`, `sv_random_token` (password di 12 byte → 24 caratteri esadecimali), `platform_open_url`, `platform_set_clipboard`.
- Produces:
```c
typedef enum { SA_NONE, SA_REDRAW, SA_OPEN_URL, SA_OPEN_FOLDER, SA_SHOW_REQUESTS, SA_COPY, SA_CREATE, SA_SET_PHP, SA_REMOVE } SitesActionKind;
typedef struct { SitesActionKind kind; char arg[1100]; } SitesAction;      // arg: URL, cartella, nome, testo
SitesView*  sites_view_create(PlatformWindow* win);
void        sites_view_destroy(SitesView* v);
void        sites_view_reload(SitesView* v, const char* web_dir, const char* ini_path, int port, int https_port, int mysql_port);
void        sites_view_draw(SitesView* v, Rect area);
SitesAction sites_view_event(SitesView* v, sEvent* evt);
bool        sites_view_apply(SitesView* v, char* err, size_t en);   // esegue SA_CREATE / SA_SET_PHP / SA_REMOVE (da un thread)
void        sites_view_done(SitesView* v, bool ok, const char* msg); // esito mostrato (procedura: Open site / Open folder)
bool        sites_view_tick(SitesView* v, uint64_t now_ms);
```
- `ViewAction` riceve `VIEW_SITES_APPLY`: la finestra chiama `sites_view_apply` con `ui_call`, poi `sites_view_done`, poi `server_panel_after_sites(p, needs_restart)` (ricarica `server.ini`, riavvia se serve, accende PHP / MySQL se la procedura l'ha chiesto).

- [ ] **Step 1:** schede: griglia di riquadri ~300×150 (colonne = larghezza / 316), riquadro "+ New site" per primo, stato vuoto con invito, rotella per scorrere; bottoni Open / HTTPS (se `https_port`), Folder (solo cartelle), Requests, menu PHP (versioni trovate + Default), menu "…" (Copy URL, Copy DB password se `.env`, Remove solo per i siti di `server.ini`). Stessi componenti del pannello (`ui_round_box`, colori `TH_*`).
- [ ] **Step 2:** procedura in un riquadro modale: indicatore 1-2-3; passo 1 quattro riquadri (Static site, PHP app, Existing folder, Dev server); passo 2 nome (controllo in diretta con `site_name_ok` e nomi esistenti, anteprima `http://NOME.localhost:PORTA/`), cartella (Existing: campo + Browse con la finestra Sfoglia esistente) o porta + comando (Dev server), versione di PHP; senza cartella web impostata, il passo 2 propone `~/SegVault/www` (Windows `%USERPROFILE%\SegVault\www`), modificabile, e la imposta; passo 3 database (casella, nome, utente, nota "MySQL protocol will be turned on, port N" se spento; per PHP app con PHP spento "PHP will be turned on"), riepilogo; Back / Next / Create, Esc chiude, Invio = Next.
- [ ] **Step 3:** collega in `server_view.c` e `window.c`; Open a server fermo lo avvia; Requests passa alla scheda Requests con il filtro del sito (voce `site` del registro).
- [ ] **Step 4: Verifica a schermo** con `SEGVAULT_UI_SCRIPT` (cartella dati di prova, non `./data`): foto della scheda vuota, dei tre passi per ogni modello, delle schede dopo la creazione, dei menu PHP e "…"; guardare ogni immagine; con il server acceso `curl -s -o /dev/null -w '%{http_code}' -H 'Host: NOME.localhost' http://127.0.0.1:PORTA/` → `200` per Static e PHP app.
- [ ] **Step 5:** `make all windows check-sizes` puliti; `make test` verde.
- [ ] **Step 6: Commit** `"GUI: Sites tab in the server panel with a card per site and a New site wizard (static, PHP app, existing folder, dev server; optional database with .env)"`.

### Task 4: documenti

**Files:** `README.md` (sezione del pannello Server), `TODO.md` (area 4: fatto / resta; P4.7 menu PHP per sito, P4.9 modelli offline), `CHANGELOG.md` ("Unreleased").

- [ ] **Step 1:** aggiorna i tre file con quello che il pannello fa ora e cosa resta (WordPress / Laravel, casella di posta per sito).
- [ ] **Step 2: Commit** `"Docs: sites panel"`.
