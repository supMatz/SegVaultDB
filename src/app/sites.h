/*
SCOPO: i siti del server per il pannello della GUI, senza grafica (testabile da solo, tests/test_sites.c): elenco
       (sottocartelle della cartella web e righe "site.NOME=" di server.ini), creazione dai modelli offline (pagina
       statica, app PHP, cartella esistente, dev server) con database facoltativo e .env, versione di PHP per sito,
       rimozione dall'elenco (mai file cancellati). server.ini si riscrive in modo atomico, conservando le righe che
       non si toccano.
*/
#ifndef SV_SITES_H
#define SV_SITES_H

#include <stdbool.h>
#include "../../include/common.h"
#include <stddef.h>

typedef enum { SITE_FOLDER, SITE_NAMED_FOLDER, SITE_PROXY } SiteKind;
typedef enum { PHP_FROM_DEFAULT, PHP_FROM_FILE, PHP_FROM_INI } PhpFrom;

typedef struct {
    char     name[64];
    SiteKind kind;
    char     target[1024];   // cartella del sito, oppure http://host:porta (SITE_PROXY)
    char     php[24];        // versione di PHP ("" = la predefinita)
    PhpFrom  php_from;
    char     db[SV_MAX_NAME_LEN];         // DB_DATABASE del suo .env ("" se non c'è)
    bool     has_public;     // cartella con public/ (Laravel): il server serve quella
    bool     has_env;
    char     proc[512];      // comando tenuto in vita con il sito (site_proc.NOME), "" se nessuno
} SiteInfo;

// siti ordinati per nome in *out (sites_free); il numero, -1 se manca la memoria. Cartella o file che mancano: 0 siti
int  sites_list(const char* web_dir, const char* ini_path, SiteInfo** out);
void sites_free(SiteInfo* v);

// nome per un sito nuovo: [a-z0-9-], da 1 a 63, senza '-' all'inizio o alla fine
bool site_name_ok(const char* name);

typedef enum { TPL_STATIC, TPL_PHP, TPL_EXISTING, TPL_DEVSERVER, TPL_WORDPRESS, TPL_LARAVEL, TPL_SYMFONY, TPL_DRUPAL, TPL_NEXTJS, TPL_SVELTEKIT } SiteTemplate;

typedef struct {
    SiteTemplate tpl;
    const char*  name;
    const char*  web_dir;      // cartella web (creata se manca, anche le intermedie)
    const char*  ini_path;     // server.ini
    const char*  folder;       // TPL_EXISTING: la cartella del sito
    int          port;         // TPL_DEVSERVER, TPL_NEXTJS, TPL_SVELTEKIT: porta del dev server su 127.0.0.1
    const char*  command;      // TPL_DEVSERVER: comando da tenere in vita (NULL / "" = nessuno)
    const char*  php;          // versione di PHP ("" / NULL = la predefinita)
    bool         make_db;      // database e utente con il nome del sito ('-' -> '_'), .env nella cartella
    const char*  db_password;
    int          mysql_port;   // per DB_PORT del .env (e DB_HOST di WordPress)
    // TPL_WORDPRESS: archivio già scaricato e il suo SHA-1 (NULL = scaricati da wordpress.org con curl) e almeno
    // 8 x 64 caratteri casuali per le chiavi di wp-config.php. TPL_LARAVEL: composer create-project (serve composer)
    const char*  archive;
    const char*  archive_sha1;
    const char*  salts;
} SiteRequest;

typedef struct {
    char folder[1024];         // cartella del sito ("" per un dev server)
    char db[SV_MAX_NAME_LEN], db_user[64];  // "" senza database
    bool env_written;          // .env scritto (false se c'era già: i valori vanno copiati a mano)
    bool needs_restart;        // riga nuova in server.ini: il server la legge all'avvio
} SiteResult;

// crea il sito; false = errore in err e niente lasciato a metà (cartella, file, righe, database, utente tolti)
bool site_create(const SiteRequest* rq, SiteResult* res, char* err, size_t en);
// versione di PHP del sito: cartella -> file .php-version; sito di server.ini -> riga site_php.NOME. "" = predefinita
bool site_set_php(const char* ini_path, const SiteInfo* s, const char* version, char* err, size_t en);
// toglie dall'elenco un sito di server.ini (site., site_php., site_proc.); i siti cartella non si tolgono da qui
bool site_remove(const char* ini_path, const char* name, char* err, size_t en);
// composer è nel PATH? (modello Laravel)
bool sites_composer_available(void);
// npm è nel PATH? (modelli Next.js e SvelteKit, creati con npx)
bool sites_npm_available(void);
// EC3: DATABASE_URL mysql://utente:password@127.0.0.1:porta/db, con la password codificata per un URL
void sites_database_url(char* out, size_t n, const char* user, const char* pw, int port, const char* db);
// esegue argv (cercato nel PATH; composer, code, npm e npx su Windows tramite cmd /c) nella cartella cwd, uscita e errori
// nel file log (NULL = scartati); il codice di uscita, -1 se non parte o supera timeout_s secondi
int  sites_run_wait(const char* const* argv, const char* cwd, const char* log, int timeout_s);
// U5: NOME.test punta a 127.0.0.1 con la riga "127.0.0.1 NOME.test # SegVault" del file hosts
bool  sites_hosts_has(const char* text, const char* name);
char* sites_hosts_edit(const char* text, const char* name, bool add);   // testo nuovo (malloc); NULL se manca la memoria
bool  sites_hosts_file_edit(const char* path, const char* name, bool add);   // name validato qui: gira come amministratore
bool  sites_hosts_file_has(const char* path, const char* name);
const char* sites_hosts_path(void);                                       // /etc/hosts, %SystemRoot%\System32\drivers\etc\hosts
// P4.22: porta MySQL cambiata: DB_PORT dei .env (con DB_HOST locale) e DB_HOST di wp-config.php dei siti passano da
// old_port a new_port. Il numero di file riscritti, -1 se manca la memoria
int  sites_update_mysql_port(const char* web_dir, const char* ini_path, int old_port, int new_port);
// righe KEY=VALUE del file ini: values[i] NULL = togli la riga; le altre righe restano com'erano (anche CRLF)
bool ini_set_keys(const char* path, const char* const* keys, const char* const* values, int n, char* err, size_t en);

#endif
