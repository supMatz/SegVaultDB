// Tipi e aiutanti condivisi dai file del server (server.c, mysql_server.c): privato di src/server, come
// exec_int.h per le query. CR-M6: server.c era di 7 000 righe.
#ifndef SV_SERVER_INT_H
#define SV_SERVER_INT_H
#ifdef _WIN32
  #define _CRT_RAND_S                 // rand_s(): numeri casuali del sistema (token)
#endif
#include "server.h"
#include "json.h"
#include "mysql_wire.h"
#include "fastcgi.h"
#include "proxy.h"
#include "mail.h"
#include "procs.h"
#include "resp.h"
#include "rewrite.h"
#include "tls.h"
#include "h2.h"
#include "cgi.h"
#include "../app/png_write.h"
#include "../bridge/db_api.h"
#include "../bridge/auth.h"
#include "../tx/binlog.h"
#include "../table/binesc.h"
#include "../app/sql_text.h"
#include "../../include/common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <iphlpapi.h>
  #include <io.h>
  typedef SOCKET sock_t;
  #define BAD_SOCK INVALID_SOCKET
  #define sock_close closesocket
  #define SEND_FLAGS 0
  typedef CRITICAL_SECTION sv_mutex;
  static inline void mx_init(sv_mutex* m)    { InitializeCriticalSection(m); }
  static inline void mx_lock(sv_mutex* m)    { EnterCriticalSection(m); }
  static inline void mx_unlock(sv_mutex* m)  { LeaveCriticalSection(m); }
  static inline bool mx_trylock(sv_mutex* m) { return TryEnterCriticalSection(m) != 0; }
  static inline void mx_destroy(sv_mutex* m) { DeleteCriticalSection(m); }
  static inline void sleep_ms(int ms) { Sleep((DWORD)ms); }
  static inline double now_ms(void) { return (double)GetTickCount64(); }
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <pthread.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <time.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <sys/un.h>
  #include <sys/mman.h>
  typedef int sock_t;
  #define BAD_SOCK (-1)
  #define sock_close close
  #define SEND_FLAGS MSG_NOSIGNAL
  typedef pthread_mutex_t sv_mutex;
  static inline void mx_init(sv_mutex* m)    { pthread_mutex_init(m, NULL); }
  static inline void mx_lock(sv_mutex* m)    { pthread_mutex_lock(m); }
  static inline void mx_unlock(sv_mutex* m)  { pthread_mutex_unlock(m); }
  static inline bool mx_trylock(sv_mutex* m) { return pthread_mutex_trylock(m) == 0; }
  static inline void mx_destroy(sv_mutex* m) { pthread_mutex_destroy(m); }
  static inline void sleep_ms(int ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
  static inline double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0                  // Windows / macOS: nessun flag (Windows non eredita i socket: P2.10)
#endif

#define LOGIN_SLOTS 1024                  // voci della tabella dei login sbagliati (P3.11: erano 64)
#define API_PREFIX      "/api/v1"     // prefisso predefinito (vedi SvServerConfig.api_prefix)
#define MAX_HEADER      (64 * 1024)   // intestazioni di una richiesta, predefinito (--max-header-size KB)
#define MIN_BODY_RATE   1024          // byte/s minimi di un corpo dopo BODY_GRACE_MS (client lentissimi: 408)
#define BODY_GRACE_MS   10000
#define MAX_PER_ADDR    32            // connessioni contemporanee da un indirizzo non locale
#define IDLE_TIMEOUT_MS 15000          // connessione keep-alive inattiva
#define HEADER_DEADLINE_MS 10000        // intestazione completa entro 10 s dal primo byte
#define MAX_PARAMS      1024

// sessione di un client: stato del motore che resta tra le richieste (vedi db_session_*)
#define SV_MAX_SESSIONS   256
#define SESSION_IDLE_MS   (5 * 60 * 1000)   // una sessione inattiva si chiude
#define TX_IDLE_MS        (30 * 1000)       // una transazione ferma si annulla (non blocca gli altri)
#define MYSQL_TX_IDLE_MS  (10 * 60 * 1000)  // protocollo MySQL: transazione aperta e connessione muta per 10 minuti
                                            // = connessione chiusa e transazione annullata (i lock si liberano)
#define SESSION_WAIT_MS   10000             // attesa massima di una richiesta per una transazione altrui
// un sito con nome (vedi SvSite): cartella oppure backend del reverse proxy
typedef struct {
    char  name[128];          // in minuscolo
    char* dir;                // NULL = proxy
    char  phost[256];         // backend del proxy
    int   pport;
    char  php[24];            // versione di PHP scelta per il sito ("" = .php-version o predefinita)
    char* proc;               // P4.10: comando tenuto in vita con il sito (NULL = nessuno)
} Site;
#define PHP_REFS 40           // pool di PHP con richieste in corso (la predefinita, le altre versioni e i gemelli con
                              // Xdebug, anche fermati)
#define PHP_VERS 8            // altre versioni di PHP
// P4.8: gemello di un pool con Xdebug, che riceve solo le richieste col cookie o il parametro XDEBUG_SESSION /
// XDEBUG_TRIGGER (le altre restano sul pool veloce). Avviato alla prima che lo chiede; state: 0 da provare,
// 1 avviato, -1 Xdebug non installato per quella versione o non parte (con svc_mx)
typedef struct { FcgiPool* pool; int state; } PhpXd;
// P4.24: pool di una versione con le impostazioni in più del segvault.json di un progetto (estensioni, ini). key:
// percorso di php-cgi + "\x1f" + righe -d ordinate; last: ultimo uso (per fermarlo dopo php_idle_ms)
#define PHP_CFG 16
typedef struct { char* key; FcgiPool* pool; double last; bool failed; } PhpCfg;

typedef struct {
    char       id[33];
    DbSession* db;
    char       user[64];
    double     last_ms;
} SvSess;

// servizi delle metriche e fasce dell'istogramma dei tempi (ms)
enum { SVC_API, SVC_WEB, SVC_PHP, SVC_CGI, SVC_PROXY, SVC_MYSQL, SVC_MAIL, SVC_OTHER, SVC_N };
static const char* const SVC_NAME[SVC_N] = { "api", "web", "php", "cgi", "proxy", "mysql", "mail", "other" };
#define LAT_N 12
static const double LAT_LE[LAT_N] = { 1, 5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000 };
#define QCURSORS 32
#define QCURSOR_IDLE_MS (5 * 60 * 1000)

struct SvServer {
    SvServerConfig cfg;
    char*          token;               // copie delle stringhe della configurazione
    char*          root_pw;             // P4.21: password di root (NULL = modalità aperta o token)
    char*          cors;
    char*          default_db;
    char*          static_dir;
    char           api[128];            // prefisso dell'API ("" = spenta)
    char*          doc_root;            // percorso assoluto di static_dir (SCRIPT_FILENAME per PHP)
    bool           bk_protected;        // static_dir e cartelle dei siti registrate con db_backup_protect
    FcgiPool*      php;                 // NULL = PHP spento
    Site*          sites;               // siti con nome (--site); quelli automatici si cercano a ogni richiesta
    int            n_sites;
    sock_t         listen_fd;
    int            port;
    sock_t         mysql_fd;            // protocollo MySQL (BAD_SOCK = spento)
    sock_t         mysql_unix_fd;       // lo stesso su un socket Unix (cfg.mysql_socket)
    sock_t         listen6_fd;          // HTTP anche su IPv6 ([::1] o [::]): "localhost" si risolve spesso in ::1
    sock_t         mail_fd;             // SMTP della cattura delle email (BAD_SOCK = spenta)
    int            mail_port;
    MailStore*     mail;
    sock_t         redis_fd;            // P4.11: Redis compatibile (BAD_SOCK = spento)
    int            redis_port;
    RespStore*     redis;
    ProcSup*       psup;                // P4.10: processi dei siti e dei progetti
    char           share_url[200];      // P4.12: indirizzo pubblico del tunnel (con svc_mx)
    char           share_pend[200];     // l'indirizzo dato da cloudflared, non ancora collegato all'edge
    char           share_host[160];     // il sito condiviso (NOME.localhost)
    char**         proc_roots;          // cartelle di progetto già guardate per i "procs" (con svc_mx)
    int            n_proc_roots;
    TlsCtx* _Atomic tls;                // HTTPS e SSL di MySQL (NULL = non ancora creato: vedi sv_tls_ctx)
    sv_mutex       tls_mx;              // una sola creazione del contesto
    bool           mysql_ssl;           // il saluto MySQL annuncia SSL (OpenSSL c'è e cert_dir è dato)
    sock_t         https_fd;
    int            https_port;
    char           tls_secret[65];      // prima riga delle connessioni del ponte TLS (vedi tls.h)
    // servizi avviabili e fermabili uno per uno (sv_server_service): configurazione copiata
    sv_mutex       svc_mx;              // fd in ascolto, pool di PHP, fd da chiudere
    char*          php_cgi_path;
    char*          php_fcgi_addr;
    char*          mail_dir;
    char*          mail_relay;          // (copie di cfg.mail_relay / mail_relay_ca: vedi mail_set_relay)
    char*          mail_relay_ca;
    char*          cert_dir;
    char*          self_exe_path;
    struct { FcgiPool* pool; int refs; bool retired; } php_refs[PHP_REFS];   // richieste PHP in corso per pool
    // P4.7: altre versioni di PHP, ognuna col suo pool avviato alla prima richiesta (con svc_mx; pv_mx: un avvio alla volta)
    struct { char ver[24]; char* path; FcgiPool* pool; bool failed; char err[200]; PhpXd xd; } pv[PHP_VERS];
    int            npv;
    PhpXd          php_xd;              // P4.8: gemello con Xdebug della predefinita
    PhpCfg         pcfg[PHP_CFG];       // P4.24: pool con le impostazioni dei progetti (con svc_mx)
    bool           pcfg_full_warned;
    sv_mutex       pv_mx;
    char           php_ver[24];         // versione della predefinita (dal percorso o da php-cgi -v; "" = non nota)
    bool           php_probed;          // php-cgi -v già chiesto (php_probe_version)
    char           pv_warned[PHP_VERS][24];   // versioni chieste e non installate, già segnalate nel log
    sock_t         to_close[8];         // socket in ascolto di servizi fermati: li chiude il ciclo di accept
    int            n_to_close;
    uint8_t*       conn_kind;           // per slot di conns[]: 0 HTTP, 1 MySQL, 2 SMTP, 3 TLS
    int            nslots;              // slot di conns[]: max_clients + max_mysql + max_smtp (P2.16)
    _Atomic long long* conn_idle;       // per slot: da quando (ms) una connessione HTTP keep-alive aspetta la richiesta (0 = al lavoro)
    uint64_t*      conn_addr;           // per slot: indirizzo remoto (hash; 0 = locale), per il limite per indirizzo
    struct { uint64_t key; int fails; double last, until; } login_fail[LOGIN_SLOTS];   // login sbagliati (utente + indirizzo, e solo indirizzo)
    char           tls_info[300];
    int            mysql_port;
    uint32_t       mysql_ids;           // id delle connessioni MySQL (anche Connections di SHOW STATUS)
    _Atomic long long my_bytes_in, my_bytes_out;   // byte del protocollo MySQL (Bytes_received / Bytes_sent)
    _Atomic long long my_aborted;       // login MySQL rifiutati (Aborted_connects)
    struct MyProc* procs;               // per slot di conns[]: connessioni MySQL (SHOW PROCESSLIST, KILL)
    atomic_int     stop;                // chiesto da un altro thread o da un gestore di segnale
    sv_mutex       conn_mx;             // conns[] e active
    sock_t*        conns;               // socket aperti (per chiuderli allo stop)
    int            active;
    sv_mutex       exec_mx;             // una richiesta alla volta sul motore
    size_t         max_header;          // byte massimi delle intestazioni (cfg.max_header o MAX_HEADER)
    FILE*          audit;               // registro di audit (scritto con exec_mx)
    bool           audit_dirty;         // righe scritte dopo l'ultimo fsync (con exec_mx)
    double         audit_synced_ms;     // ultimo fsync del registro (solo il ciclo di accept)
    // statistiche e registro (protetti da conn_mx)
    double         started_ms;
    long long      n_requests, n_errors, n_rows, n_slow;
    FILE*          slow;                // registro delle query lente (PD4, scritto con conn_mx)
    // metriche (GET /api/v1/metrics, P2.12): richieste per servizio e classe di stato, tempi in un istogramma
    unsigned long long m_req[SVC_N][6];        // [servizio][1xx..5xx, altro]
    unsigned long long m_lat[SVC_N][LAT_N + 1]; // conteggi per fascia (non cumulativi; l'ultima = oltre)
    double         m_lat_sum[SVC_N];
    // cursori di /query (max_rows): il resto di un risultato, letto a pagine con {"cursor": "..."}
    struct QCursor { char id[40]; char user[64]; QueryResult* r; int pos; double last; bool objects, big_str; } cursors[QCURSORS];
    double         exec_since;          // inizio della richiesta che usa il motore (0 = libero)
    bool           timed_out;           // il watchdog ha interrotto la richiesta in corso
    SvLogEntry     log[SV_LOG_MAX];     // anello: log[(seq - 1) % SV_LOG_MAX]
    SvBucket       series[SV_SERIES_MAX]; // anello per secondo: series[sec % SV_SERIES_MAX]
    SvSess         sess[SV_MAX_SESSIONS];  // sessioni dei client (protette da exec_mx)
    bool           reaper_on;              // thread che chiude le sessioni ferme (CR-M10)
#ifdef _WIN32
    HANDLE         reaper;
#else
    pthread_t      reaper;
#endif
    struct InnerPool* inner;            // pool fisso per gli stream HTTP/2 in memoria (NULL = non ancora avviato)
    // pagine di amministrazione (SV_ADMIN_HOST): chiave dell'installazione che firma i cookie di sessione e codici dei
    // link monouso (con conn_mx)
    uint8_t        admin_key[32];
    char           admin_code[4][48];
    double         admin_code_exp[4];
    double         admin_fail_t0;       // accesso con la password: inizio del minuto dei tentativi sbagliati (conn_mx)
    int            admin_fail_n;
    bool           inner_registered;    // sv_inner_register fatto per port
};

typedef struct {
    SvServer* s;
    sock_t    fd;
    int       slot;
    char      client[48];
    int       client_port;
    bool      mysql;                   // connessione col protocollo MySQL
    bool      smtp;                    // connessione SMTP (cattura delle email)
    bool      redis;                   // connessione Redis (P4.11)
    bool      tls;                     // connessione HTTPS da decifrare (porta https)
    bool      https;                   // richieste arrivate dal ponte TLS
    TlsConn*  mytls;                   // protocollo MySQL cifrato (dopo la richiesta SSL del client)
    bool      unix_sock;               // arrivata dal socket Unix (canale sicuro come TLS: password in chiaro ammessa)
} Conn;

// ── richiesta / risposta ────────────────────────────────────────

typedef struct {
    char   method[16];
    char   uri[8192];                   // destinazione grezza, come arrivata (REQUEST_URI); più lunga: 414
    char   path[4096];                  // decodificato (%xx)
    char   query[RW_QUERY_MAX];         // grezzo, dopo '?' (8 KB dal client; dopo una regola QSA fino a 16 KB)
    bool   http10;
    bool   keep_alive;
    bool   has_length;
    bool   chunked;
    size_t content_length;
    char   content_type[256];
    char   auth[4096];                  // token lunghi (JWT, OAuth): mai troncati, oltre si risponde 431
    char   user[64];                    // utente autenticato (Basic) o "" (root: token o nessun login)
    char   session[80];                 // header X-SegVault-Session
    bool   tunneled;                    // P4.12: arrivata da un tunnel pubblico (Cloudflare, ngrok, ...): non è di questo
                                        // computer anche se la connessione viene da 127.0.0.1 (vedi client_is_local)
    char   origin[256];
    char   host[256];
    char*  body;                        // NUL-terminato
    size_t body_len;
    char*  headers;                     // copia delle righe d'intestazione (solo con PHP: diventano HTTP_*)
    char   range[128];                  // Range: bytes=...
    char   if_none_match[256];
    char   if_modified_since[64];
    bool   accept_gzip;                 // Accept-Encoding comprende gzip
    const char* client;                 // indirizzo e porta del client (REMOTE_ADDR / REMOTE_PORT)
    int    client_port;
    int    peer_local_port;             // porta del server su cui è arrivata (TCP; 0 = non nota: ponte TLS, HTTP/2 interno)
    // sito scelto dall'Host (vedi resolve_site)
    const char* root;                   // cartella del sito (NULL = nessuna)
    char   root_buf[4096];
    char   root_abs[4096];              // percorso assoluto (DOCUMENT_ROOT di PHP)
    const Site* proxy;                  // sito servito da un altro server (reverse proxy)
    char   site[128];                   // nome del sito ("" = quello predefinito)
    char   no_site[128];                // NOME.localhost / NOME.test senza un sito con quel nome (404 per le pagine)
    bool   upgrade;                     // Upgrade: websocket
    sock_t fd;                          // socket del client (risposte di PHP in streaming)
    bool   https;                       // arrivata su HTTPS
    int    https_port;
    bool   rw_done;                     // .htaccess già applicato
    bool   no_listing;                  // Options -Indexes in un .htaccess
    bool   admin_host;                  // Host = SV_ADMIN_HOST: solo pagine di amministrazione, nessun sito
    bool   admin_hdr;                   // X-SegVault-Admin presente (le modifiche lo vogliono: da un'altra origine
                                        // un header personalizzato chiede un preflight CORS, che non si concede)
    char   admin_cookie[200];           // valore del cookie sv_admin
    char   fetch_site[24];              // Sec-Fetch-Site
} Request;

typedef struct {
    int         status;
    const char* content_type;
    JsonBuf     body;
    const char* extra_headers;          // righe "Nome: valore\r\n" già formattate
    char*       own_headers;            // intestazioni allocate (risposte di PHP), liberate dopo l'invio
    char        ctype[160];             // Content-Type scelto da PHP
    FILE*       file;                   // file statico inviato a pezzi (corpo vuoto), chiuso dopo l'invio
    long long   file_off, file_len;     // parte del file da inviare (Range)
    bool        close;
    char        detail[120];            // per il registro: SQL eseguito o errore
    long long   rows;                   // righe restituite
    char        client[48];             // indirizzo del client (registro di audit)
    const char* svc;                    // servizio per il registro ("web" se NULL)
    bool        streamed;               // già inviata a pezzi (PHP in streaming): serve_one non la rimanda
    long long   streamed_bytes;
} Response;

// ── SHOW PROCESSLIST / KILL ──────────────────────────────────────
// Ogni connessione MySQL ha la sua voce (sotto conn_mx); cancel è il suo flag di annullamento, guardato dalle
// scansioni del motore del suo thread (sv_scan_set_cancel). Si gestiscono senza entrare nel motore: la
// connessione da fermare può essere proprio quella che lo sta usando.
typedef struct MyProc {
    bool       used, busy;
    atomic_bool kill_conn;              // scritto da KILL sotto conn_mx, letto senza dal ciclo del binlog dump
    uint32_t   id;
    char       user[64], host[64], db[SV_MAX_NAME_LEN];
    double     since;                   // inizio del comando in corso (o della connessione)
    char       info[200];               // istruzione in corso
    atomic_int cancel;
} MyProc;

#define GZIP_MIN   1024                // corpi più piccoli: la compressione non conviene
#define GZIP_MAX   (8u << 20)          // corpi più grandi: troppa CPU per richiesta

// buffer di lettura di una connessione; pacchetto del protocollo MySQL
typedef struct {
    char*  data;
    size_t len, cap;
} InBuf;
typedef struct { uint8_t* p; size_t n; uint8_t seq; } MyPkt;

// ── funzioni condivise fra i file del server ──
TlsCtx* sv_tls_ctx(SvServer* s, char* err, size_t errsz);   // contesto TLS, creato alla prima richiesta (M1)
bool basic_login(SvServer* s, const char* b64, const char* client, char* user, size_t un, double* wait);
void mail_events(SvServer* s, Request* rq, Response* rs);
void live_events(SvServer* s, Request* rq, Response* rs);   // live.c
char* live_query_prepare(SvServer* s, Request* rq, Response* rs, char* dbname, size_t dbn, bool* objects);   // api.c
void live_query_run(SvServer* s, Response* out, const char* script, const char* dbname, bool objects, const char* user);
extern const char LIVE_JS[];
extern const size_t LIVE_JS_LEN;
bool is_loopback_host(const char* h);
void admin_route(SvServer* s, Request* rq, Response* rs);
bool admin_key_load(SvServer* s);
#ifdef _WIN32
int sv_win_private(const char* path, int is_dir);      // src/platform/win_acl.c
#endif
void proj_procs(SvServer* s, const char* root);
bool php_xdebug_trigger(const Request* rq);
FcgiPool* php_xd_swap(SvServer* s, FcgiPool* base, const char* ver);
void php_wanted(SvServer* s, const Request* rq, char* out, size_t n);
void php_site_version(SvServer* s, const char* name, const char* root, char* out, size_t n);
void php_release(SvServer* s, FcgiPool* p);
bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn);
bool php_installed(SvServer* s, const char* ver);
FcgiPool* php_cfg_swap(SvServer* s, FcgiPool* base, const char* extra, const char* ver, const char* where);
FcgiPool* php_acquire(SvServer* s, const char* want, char* used, size_t un, char* err, size_t errsz);
bool admin_moved(SvServer* s, const Request* rq, Response* rs, const char* path);
const char* status_text(int st);
void set_own_headers(Response* rs, const char* text);
void resolve_site(SvServer* s, Request* rq);
bool path_is(const char* path, int kind);
void page_start(JsonBuf* b, const char* title);
void no_site_page(SvServer* s, Request* rq, Response* rs);
bool no_site_here(const Request* rq);
void html_esc(JsonBuf* b, const char* t);
void handle_web(SvServer* s, Request* rq, Response* rs);
const Site* find_site(SvServer* s, const char* name, size_t n);
// sito che contiene la cartella dir (casella della posta di mail(), P4.14)
bool site_of_dir(SvServer* s, const char* dir, char* out, size_t cap);
void dashboard(SvServer* s, Response* rs);
bool compressible(const char* ctype);
bool client_is_local(const Request* rq);
const char* ci_strstr(const char* h, const char* n);
bool valid_ident(const char* s);
int url_decode(const char* in, size_t n, char* out, size_t outsz, bool plus_space);
bool secret_equal(const char* a, const char* b);
void reaper_start(SvServer* s);
void reaper_join(SvServer* s);
bool query_param(const char* q, const char* name, char* out, size_t outsz);
void qcursor_drop(struct QCursor* c);
void json_error(Response* rs, int status, const char* fmt, ...);
void handle_sessions(SvServer* s, Request* rq, Response* rs, const char* rest);
void handle_query(SvServer* s, Request* rq, Response* rs);
void handle_endpoint_list(SvServer* s, Request* rq, Response* rs, const char* db);
void handle_endpoint(SvServer* s, Request* rq, Response* rs, const char* name, const char* db, const char* sql, const char* runas);
void handle_catalog(SvServer* s, const char* user, const char* rest, Response* rs);
int endpoint_lookup(SvServer* s, const char* db, const char* name, char** sql_out, bool* is_public, char* runas, size_t runas_n, char* err, size_t errn);
void audit_sync_tick(SvServer* s);
int sock_local_port(sock_t fd);
int peer_same_user(sock_t fd, bool unix_sock, const char* ip, int port, int local_port);
bool fill(sock_t fd, InBuf* in, size_t need, atomic_int* stop);
void serve_mysql(Conn* c);
void set_timeout(sock_t fd, int ms);
bool send_all(sock_t fd, const char* p, size_t n);
void one_line(char* out, size_t outsz, const char* s);
bool my_read(SvServer* s, Conn* c, InBuf* in, MyPkt* out, size_t max);
int my_login(SvServer* s, Conn* c, InBuf* in, MwOut* o, const MwLogin* lg, const uint8_t scramble[20], char* user, size_t un, char* msg, size_t msz);
void login_succeeded(SvServer* s, const char* user, const char* addr);
void login_failed(SvServer* s, const char* user, const char* addr);
double login_blocked(SvServer* s, const char* user, const char* addr);
void log_entry(SvServer* s, const char* client, const char* svc, const char* method, const char* path, const char* detail, const char* user, int status, double ms, long long rows);
void log_entry_site(SvServer* s, const char* site, const char* client, const char* svc, const char* method, const char* path,
                    const char* detail, const char* user, int status, double ms, long long rows);
void lock_wait_leave(void* ud);
void lock_wait_enter(void* ud);
bool in_transaction(void);
bool exec_timed_out(SvServer* s);
void exec_end(SvServer* s);
void exec_begin(SvServer* s);
void slow_stmt(SvServer* s, const char* client, const char* user, const char* stmt, double ms, long long rows);
void audit_stmt(SvServer* s, const Response* rs, const char* user, const char* stmt, const QueryResult* r);

#endif
