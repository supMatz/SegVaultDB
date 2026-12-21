/*
SCOPO: server HTTP/JSON di SegVault: espone il motore (db_api.h) a siti web,
       app desktop e qualsiasi linguaggio con un client HTTP.

       Il motore ha un solo stato di sessione (database corrente, transazione aperta):
       le richieste vengono eseguite una alla volta; senza sessione ognuna è un'unità chiusa,
       con una sessione (POST /api/v1/sessions) database e transazione restano tra le richieste
       (vedi docs/API.md). Le connessioni sono servite da thread separati, quindi un
       client lento non blocca gli altri mentre invia o riceve.
*/
#ifndef SV_SERVER_H
#define SV_SERVER_H

#include <stdbool.h>
#include <stddef.h>

// un sito con un nome: "blog" risponde a http://blog.localhost e http://blog.test (anche ai
// sottodomini: api.blog.localhost), un nome con un punto ("shop.example.com") solo a sé stesso
typedef struct {
    const char* name;
    const char* target;       // cartella del sito, oppure "http://host:porta" / "porta" (reverse proxy verso
                              // un dev server: Vite, Next.js, Express, Django, ...; WebSocket compresi)
    const char* php;          // P4.7: versione di PHP del sito ("8.3"); NULL = quella scritta nel file .php-version
                              // della cartella (o di quella sopra public/), altrimenti la predefinita
    const char* proc;         // P4.10: comando tenuto in vita con il sito ("npm run dev"): parte con il server, nella
                              // cartella del sito (per un proxy in quella del server, con PORT = la porta del proxy),
                              // riavviato se esce, fermato con il server. NULL = nessuno
} SvSite;

// P4.7: una versione di PHP installata accanto a quella predefinita (php_cgi), avviata alla prima richiesta di un
// sito che la chiede
typedef struct {
    const char* version;      // "8.3" o "8.3.12" (si confrontano maggiore e minore)
    const char* php_cgi;      // percorso del suo php-cgi
} SvPhpVersion;

typedef struct {
    const char* bind_addr;    // indirizzo IPv4 (default 127.0.0.1)
    int         port;         // 0 = porta libera scelta dal sistema (vedi sv_server_port)
    const char* token;        // se non NULL: le richieste /api richiedono "Authorization: Bearer <token>"
    const char* root_password;// P4.21: se non NULL (e senza token): root col protocollo MySQL vuole questa password, salvo
                              // lo stesso utente del sistema operativo del server (socket Unix; su Linux anche TCP
                              // locale), che entra senza come prima; l'API da un altro utente del sistema la vuole come
                              // "Authorization: Bearer <password>". NULL = modalità aperta (qualunque nome entra come root)
    const char* cors_origin;  // se non NULL: origine ammessa per le chiamate dal browser ("*" = tutte)
    const char* default_db;   // database usato quando la richiesta non ne indica uno
    const char* static_dir;   // se non NULL: file statici serviti fuori da /api (una web app)
    size_t      max_body;     // byte massimi del corpo di una richiesta (0 = 128 MB); anche post_max_size /
                              // upload_max_filesize del php-cgi avviato da SegVault: un solo limite
    size_t      max_header;   // byte massimi delle intestazioni di una richiesta (0 = 64 KB; più: 431)
    int         max_per_addr; // connessioni contemporanee da un indirizzo non locale (0 = 32)
    int         max_clients;  // connessioni HTTP (e HTTPS) contemporanee (0 = 64, 256 con HTTPS)
    int         max_mysql;    // connessioni MySQL contemporanee, @@max_connections (0 = 151 come MariaDB)
    int         max_smtp;     // connessioni SMTP contemporanee (0 = 16)
    int         timeout_ms;   // una richiesta che lavora più a lungo viene interrotta (0 = mai)
    bool        quiet;        // niente log delle richieste su stderr
    bool        require_login;// le richieste /api devono avere utente e password (Authorization: Basic)
                              // o il token; ogni query gira con i permessi dell'utente (vedi auth.h)
    bool        mysql;        // ascolta anche col protocollo di rete MySQL (driver mysqli, PDO, JDBC, client mysql)
    int         mysql_port;   // porta MySQL (0 = libera scelta dal sistema; vedi sv_server_mysql_port)
    const char* mysql_socket; // POSIX: anche un socket Unix per MySQL (PHP lo usa con 'localhost': mysqli /
                              // pdo_mysql default_socket); NULL = nessuno
    const char* audit_file;   // se non NULL: ogni istruzione che non è una lettura viene aggiunta a questo
                              // file (ora, client, utente, database, esito, testo)
    const char* slow_log;     // PD4: se non NULL, le query che durano almeno long_query_ms vanno in questo file,
                              // nel formato del registro delle query lente di MySQL (mysqldumpslow, pt-query-digest)
    double      long_query_ms;// soglia delle query lente (<= 0: 1000 ms); conta anche Slow_queries senza il file
    // PHP nella cartella del sito (static_dir), via FastCGI (vedi fastcgi.h); senza, un .php non viene servito
    const char* php_cgi;      // percorso di php-cgi: SegVault avvia e sorveglia php_workers processi
    const char* php_fcgi;     // oppure un backend già avviato: "host:porta" o "unix:/percorso.sock" (php-fpm)
    int         php_workers;  // processi php-cgi (0 = 4): richieste PHP eseguite insieme
    // P4.12: condivide un sito su Internet con un tunnel "quick" di cloudflared (nessun account): il nome di un sito
    // (--site, o una cartella della cartella web) o "localhost" per la radice. Solo il sito: API e pagine di
    // amministrazione rispondono 403 alle richieste del tunnel. cloudflared dal PATH o da SEGVAULT_CLOUDFLARED
    const char* share;
    bool        allow_procs;  // P4.10: anche i "procs" dei segvault.json dei progetti (alla prima richiesta al sito). Spento:
                              // una cartella copiata da altri non deve poter avviare programmi solo perché è servita
    int         php_idle_ms;  // P4.24: un pool con le impostazioni di un segvault.json si ferma dopo tanto senza richieste
                              // (0 = 10 minuti); riparte alla richiesta seguente
    const SvPhpVersion* php_versions;   // P4.7: altre versioni (vedi fcgi_find_php_versions), solo con php_cgi
    int         n_php_versions;
    bool        php_start_off;// PHP configurato ma spento all'avvio (si accende con sv_server_service)
    const char* api_prefix;   // dove sta l'API HTTP (NULL = "/api/v1"; "none" = spenta, resta il protocollo MySQL).
                              // Con PHP le richieste sotto il prefisso che non sono dell'API vanno al sito
    // siti (virtual host). Ogni sottocartella di static_dir è anche un sito automatico:
    // www/blog -> http://blog.localhost:PORTA (i browser risolvono *.localhost da soli), con
    // www/blog/public come radice se la cartella non ha un index (Laravel, Symfony)
    const SvSite* sites;
    int         n_sites;
    bool        no_auto_sites;// niente siti automatici dalle sottocartelle
    bool        dir_listing;  // elenco dei file di una cartella senza index (come Apache "Indexes")
    bool        no_htaccess;  // ignora i file .htaccess (di default si applicano come in Apache, vedi rewrite.h)
    bool        cgi;          // esegue i programmi CGI del sito: .cgi, .pl, .py, .rb (vedi cgi.h)
    // cattura delle email (vedi mail.h): un server SMTP che tiene i messaggi invece di consegnarli,
    // visibili su http://localhost:PORTA/.segvault/mail. Con PHP, mail() arriva qui da solo
    bool        mail;
    int         mail_port;    // porta SMTP (0 = libera scelta dal sistema; vedi sv_server_mail_port)
    const char* mail_dir;     // cartella dei messaggi (.eml)
    // pagine di amministrazione (cruscotto, posta catturata): solo su http://segvault.localhost:PORTA/.segvault/, con un
    // cookie di sessione firmato con la chiave dell'installazione salvata qui (DATA/admin-key, solo il proprietario).
    // NULL = chiave in memoria (le sessioni valgono fino alla chiusura). Vedi sv_server_admin_link
    const char* admin_key_file;
    // P4.11: Redis compatibile (vedi resp.h) sempre e solo su 127.0.0.1: accetta qualsiasi password, come un Redis
    // senza requirepass, quindi non va mai sulla rete anche con l'accesso dalla rete locale
    bool        redis;
    int         redis_port;   // 0 = libera scelta dal sistema (vedi sv_server_redis_port); 6379 è quella di Redis
    int         redis_max_mb; // memoria massima dei dati (0 = 256 MB): oltre, le scritture sono rifiutate (OOM)
    int         mail_max_mb;  // spazio massimo dei messaggi tenuti, poi si cancellano i più vecchi (0 = 512 MB)
    const char* mail_relay;   // server SMTP vero per "inoltra" (vedi mail_set_relay); NULL = spento
    const char* mail_relay_ca;   // CA con cui verificarlo (NULL = quelle del sistema)
    // HTTPS (vedi tls.h): OpenSSL caricato all'avvio, CA locale in cert_dir, un certificato per sito
    bool        https;
    int         https_port;   // 0 = libera scelta dal sistema (vedi sv_server_https_port)
    const char* cert_dir;     // cartella della CA (default "certs")
    bool        http2;        // HTTP/2 sulle connessioni HTTPS (ALPN "h2")
    const char* self_exe;     // eseguibile di SegVault (sendmail_path di PHP: "EXE --sendmail PORTA");
                              // NULL = cercato da solo
} SvServerConfig;

typedef struct SvServer SvServer;

// P4.21: la password di root della cartella dei dati (DATA_DIR/root-password, leggibile solo dal proprietario).
// Se il file c'è la legge; se non c'è e create è true la genera (20 caratteri casuali) e la salva. true = in out
bool sv_root_password(const char* data_dir, bool create, char* out, size_t n, bool* created);

// Origine delle pagine di amministrazione: un host tutto loro, mai un sito (il sito alla radice di localhost, come
// htdocs di XAMPP, non ha la loro origine e il suo JavaScript non le legge). I browser e curl risolvono *.localhost
// su questo computer (RFC 6761)
#define SV_ADMIN_HOST "segvault.localhost"
// link monouso (10 minuti) che apre le pagine di amministrazione e lascia nel browser il cookie di sessione (30 giorni):
// "http://segvault.localhost:PORTA/.segvault/login?code=...[&next=/.segvault/...]". next: pagina dopo l'accesso
// (solo sotto /.segvault/), NULL = il cruscotto. La GUI lo apre a ogni clic; il server lo stampa all'avvio; via API:
// POST /api/v1/admin-link (con il token / la password di root)
bool sv_server_admin_link(SvServer* s, const char* next, char* out, size_t n);

// statistiche (per il pannello della GUI e GET /api/v1/status)
typedef struct {
    long long requests;       // richieste servite
    long long errors;         // risposte 4xx / 5xx
    long long rows_sent;      // righe restituite dalle query
    long long slow_queries;   // query oltre long_query_ms (Slow_queries)
    int       connections;    // connessioni aperte adesso
    double    uptime_s;
    bool      busy;           // una richiesta sta usando il motore
} SvStats;

// una richiesta servita (registro delle ultime SV_LOG_MAX)
#define SV_LOG_MAX 200
typedef struct {
    long long seq;            // numero progressivo (1 = la prima)
    char      when[9];        // "HH:MM:SS"
    char      method[8];
    char      path[96];
    char      client[48];     // indirizzo del client
    char      detail[120];    // primo statement SQL o messaggio d'errore
    char      user[64];       // utente del login ("" = token o nessun login)
    char      svc[8];         // servizio: "web", "php", "api", "proxy", "mysql" (una query), "mail" (un messaggio)
    char      site[48];       // sito della richiesta HTTP ("blog" per blog.localhost); "" per API, MySQL, posta
    int       status;
    double    ms;
} SvLogEntry;

// attività di un secondo (pagina Monitor): gli ultimi SV_SERIES_MAX secondi
#define SV_SERIES_MAX 300
typedef struct {
    long long sec;            // secondi dall'avvio del server
    int       requests, errors;
    double    total_ms, max_ms;
    long long rows;
} SvBucket;

// apre il socket in ascolto (il motore deve essere già inizializzato con db_init)
SvServer* sv_server_start(const SvServerConfig* cfg, char* err, size_t errsz);
int       sv_server_port(const SvServer* s);
int       sv_server_mysql_port(const SvServer* s);   // 0 se il protocollo MySQL è spento
int       sv_server_mail_port(const SvServer* s);    // 0 se la cattura delle email è spenta
int       sv_server_redis_port(const SvServer* s);   // 0 se Redis è spento
// P4.12: indirizzo pubblico della condivisione ("https://...trycloudflare.com"), "" finché il tunnel non è collegato,
// "!" SV_SHARE_BLOCKED se cloudflared non raggiunge Cloudflare
#define SV_SHARE_BLOCKED "Cloudflare Tunnel cannot get out on port 7844 (UDP and TCP): a VPN or a firewall blocks it; leave SegVault out of the VPN (Mullvad: mullvad-exclude) or allow the port"
void      sv_server_share_url(SvServer* s, char* out, size_t n);
// U6: apre il tunnel verso il sito nm (come --share) con il server in funzione, al posto di quello di prima;
// NULL o "" lo chiude. false (con err) se il nome non va o cloudflared non c'è
bool      sv_server_share(SvServer* s, const char* nm, char* err, size_t errsz);
int       sv_server_mail_count(SvServer* s);         // messaggi catturati
// gli ultimi messaggi catturati, dal più recente (al massimo 16): quanti scritti in out
typedef struct { long id; long long when; char site[64]; char from[256]; char subject[512]; } SvMailItem;
int       sv_server_mail_recent(SvServer* s, SvMailItem* out, int max);
int       sv_server_https_port(const SvServer* s);   // 0 se HTTPS è spento
// servizi accesi e spenti con il server in funzione, senza toccare gli altri (porte e cartelle quelle
// della configurazione). Spegnere chiude anche le connessioni di quel servizio; con PHP le richieste in
// corso finiscono prima che i processi php-cgi si fermino.
typedef enum { SV_SVC_PHP = 1, SV_SVC_MYSQL, SV_SVC_MAIL, SV_SVC_HTTPS, SV_SVC_REDIS } SvService;
bool      sv_server_service(SvServer* s, SvService svc, bool on, char* err, size_t errsz);
bool      sv_server_service_on(const SvServer* s, SvService svc);
const char* sv_server_tls_info(const SvServer* s);   // libreria TLS e CA ("" se spento)
const char* sv_server_php(const SvServer* s);
const char* sv_server_api_prefix(const SvServer* s);  // "/api/v1", "" se l'API HTTP è spenta         // descrizione del backend PHP ("" se spento)
void      sv_server_run(SvServer* s);     // accetta connessioni finché non viene chiamato sv_server_stop
void      sv_server_stop(SvServer* s);    // chiamabile da un altro thread o da un gestore di segnale
void      sv_server_free(SvServer* s);    // chiude le connessioni rimaste e libera tutto

// lettura thread-safe (copie): statistiche e ultime richieste, dalla più recente
void      sv_server_stats(SvServer* s, SvStats* out);
int       sv_process_threads(void);            // thread del processo (Linux: /proc/self/status), -1 se non si sa
int       sv_server_recent(SvServer* s, SvLogEntry* out, int max);
// gli ultimi n secondi fino ad adesso, dal più vecchio (i secondi senza richieste valgono zero)
int       sv_server_series(SvServer* s, SvBucket* out, int n);

// porte della configurazione già occupate (web, MySQL, posta, HTTPS), tutte insieme, con il programma che
// le usa quando si riesce a saperlo: "port 3306 (MySQL) is used by mysqld (pid 812)". 0 = tutte libere
int       sv_ports_check(const SvServerConfig* cfg, char* msg, size_t msgsz);
// chi è in ascolto su una porta TCP ("mysqld (pid 812)"); false se non si sa
bool      sv_port_owner(int port, char* out, size_t outsz);
// P4.22: la porta di un errore "port N ... is in use" (0 se l'errore non è di una porta) e la prima porta dopo from
// su cui si può ascoltare a bind_addr (0 se nessuna nelle 200 seguenti): per proporre "usa la porta N"
int       sv_busy_port(const char* err);
int       sv_next_free_port(const char* bind_addr, int from);
int       sv_busy_segvault_pid(const char* err);     // P4.22: un altro SegVault tiene la porta? il suo pid
bool      sv_stop_segvault(int pid, int wait_ms, char* err, size_t errsz);

// token casuale (hex, 2*bytes caratteri + NUL) dalla sorgente casuale del sistema
bool      sv_random_token(char* out, int bytes);

// indirizzo IPv4 di questa macchina sulla rete locale (per mostrare l'URL raggiungibile da altri)
bool      sv_local_ip(char* out, size_t n);

#endif
