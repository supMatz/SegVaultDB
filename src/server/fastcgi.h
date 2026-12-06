/*
SCOPO: client FastCGI per eseguire PHP (come Apache + mod_fcgid in XAMPP o nginx + php-fpm).
       Due modi:
       - gruppo di processi php-cgi avviati e sorvegliati da SegVault (`php-cgi -b 127.0.0.1:PORTA`,
         uno per richiesta contemporanea; un processo che esce viene riavviato);
       - un backend esterno già in ascolto (php-fpm): "host:porta" oppure "unix:/percorso.sock".
       Nessuna dipendenza esterna. Specifica: https://fastcgi-archives.github.io/FastCGI_Specification.html
*/
#ifndef SV_FASTCGI_H
#define SV_FASTCGI_H

#include <stdbool.h>
#include <stddef.h>
#include "json.h"

typedef struct FcgiPool FcgiPool;

// una variabile CGI (nome / valore) passata a PHP
typedef struct {
    const char* name;
    const char* value;
} FcgiParam;

// avvia `workers` processi php-cgi (0 = 4); NULL + messaggio in err se l'eseguibile non parte
// ini: impostazioni "chiave=valore" passate a ogni processo con -d (n_ini voci, anche 0)
FcgiPool* fcgi_pool_spawn(const char* php_cgi, int workers, const char* const* ini, int n_ini, char* err, size_t errsz);
// backend esterno: "host:porta" (TCP) o "unix:/run/php/php-fpm.sock" (solo Linux)
FcgiPool* fcgi_pool_external(const char* addr, char* err, size_t errsz);
void      fcgi_pool_free(FcgiPool* p);     // ferma i processi avviati
const char* fcgi_pool_describe(const FcgiPool* p);   // "php-cgi ×4 (/usr/bin/php-cgi)" o l'indirizzo

// esegue una richiesta: `out` riceve l'uscita di PHP così com'è (intestazioni CGI + corpo),
// `errout` quello che PHP scrive su stderr (avvisi, errori). timeout_ms = 0: nessun limite.
// Ritorna 0 se riuscita, altrimenti un codice HTTP: 502 (PHP non risponde), 503 (tutti occupati),
// 504 (tempo scaduto); err spiega il motivo.
// on_output (facoltativo): chiamata dopo ogni pezzo d'uscita con tutto quello che è in `out`; può
// consumarlo (inviarlo al client e svuotare out->len) per le risposte in streaming. false = il client
// non c'è più: la richiesta si interrompe (ritorna 499)
typedef bool (*FcgiOnOutput)(void* ctx, JsonBuf* out);
int fcgi_request(FcgiPool* p, const FcgiParam* params, int nparams, const char* body, size_t body_len,
                 int timeout_ms, size_t max_out, JsonBuf* out, JsonBuf* errout, char* err, size_t errsz,
                 FcgiOnOutput on_output, void* ctx);

// cerca php-cgi: cartella php/ accanto all'eseguibile o in quella corrente, poi il PATH.
// false se non c'è.
bool fcgi_find_php_cgi(char* out, size_t outsz);

// ── più versioni di PHP (P4.7) ──
// versione nel percorso di un php-cgi: "php/8.3/php-cgi", "php/php-8.3.12-nts-Win32-vs16-x64/php-cgi.exe",
// "/usr/bin/php-cgi8.3", "/usr/bin/php-cgi83", "/usr/bin/php83-cgi" -> "8.3" / "8.3.12". false se non c'è
bool fcgi_version_from_path(const char* php_cgi, char* out, size_t outsz);
// stessa versione maggiore.minore ("8.3" e "8.3.12" sì, "8.3" e "8.30" no)
bool fcgi_version_match(const char* want, const char* have);
// versioni installate: le sottocartelle di php/ accanto all'eseguibile (o di $SEGVAULT_PHP_DIR) con un php-cgi, e
// sul PATH i php-cgi con la versione nel nome (Debian / Ubuntu php-cgi8.3, pacchetti php83 / php-cgi83). Una voce
// per versione, la più recente prima; ritorna quante (al più max)
typedef struct { char version[24]; char path[1024]; } FcgiPhpVersion;
int fcgi_find_php_versions(FcgiPhpVersion* out, int max);

// PHP senza configurazione: se accanto a php-cgi non c'è un php.ini (lo zip di PHP per Windows non lo
// ha) ma c'è la cartella ext/, impostazioni "-d" che attivano le estensioni presenti (mysqli,
// pdo_mysql, openssl, mbstring, curl, gd, intl, zip, ...) e valori da sviluppo (errori visibili,
// upload grandi). Scrive fino a max voci in out (ognuna < 1400 byte); ritorna quante
int  fcgi_zero_config(const char* php_cgi, char out[][1400], int max);

// php.ini di quel php-cgi: il percorso (accanto all'eseguibile); se manca e create, lo crea da
// php.ini-development (o da zero) con le estensioni presenti già attive. false se non si può
bool fcgi_php_ini(const char* php_cgi, bool create, char* path, size_t pathsz);

// P4.8: Xdebug per quel php-cgi (avviato con le impostazioni ini). true se c'è: in zend l'impostazione da aggiungere
// ("zend_extension=PERCORSO" o "zend_extension=xdebug"), "" se la configurazione di PHP lo carica già. Cerca prima
// il file in ext/ accanto all'eseguibile (php_xdebug*.dll, xdebug.so), poi (non Windows) lo chiede a php-cgi -m
// driver MySQL (mysqli, pdo_mysql) presenti ma spenti nel php.ini del PHP di sistema: le righe "extension=..." per
// caricarli (cache per eseguibile); 0 se già caricati, assenti o su Windows
int  fcgi_db_exts(const char* php_cgi, char out[][32], int max);
bool fcgi_xdebug_find(const char* php_cgi, const char* const* ini, int n_ini, char* zend, size_t zn);

#endif
