/*
SCOPO: server HTTP/1.1 minimo (socket POSIX / Winsock) e API JSON sopra db_api.h.
       Nessuna dipendenza esterna. Vedi server.h e docs/API.md.
*/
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
#include "../widgets/png_write.h"
#include "../bridge/db_api.h"
#include "../bridge/auth.h"
#include "../table/binesc.h"
#include "../widgets/sql_text.h"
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
  static void mx_init(sv_mutex* m)    { InitializeCriticalSection(m); }
  static void mx_lock(sv_mutex* m)    { EnterCriticalSection(m); }
  static void mx_unlock(sv_mutex* m)  { LeaveCriticalSection(m); }
  static bool mx_trylock(sv_mutex* m) { return TryEnterCriticalSection(m) != 0; }
  static void mx_destroy(sv_mutex* m) { DeleteCriticalSection(m); }
  static void sleep_ms(int ms) { Sleep((DWORD)ms); }
  static double now_ms(void) { return (double)GetTickCount64(); }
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
  static void mx_init(sv_mutex* m)    { pthread_mutex_init(m, NULL); }
  static void mx_lock(sv_mutex* m)    { pthread_mutex_lock(m); }
  static void mx_unlock(sv_mutex* m)  { pthread_mutex_unlock(m); }
  static bool mx_trylock(sv_mutex* m) { return pthread_mutex_trylock(m) == 0; }
  static void mx_destroy(sv_mutex* m) { pthread_mutex_destroy(m); }
  static void sleep_ms(int ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
  static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }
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
    char           share_host[160];     // il sito condiviso (NOME.localhost)
    char*          proc_roots[64];      // cartelle di progetto già guardate per i "procs" (con svc_mx)
    int            n_proc_roots;
    TlsCtx*        tls;                 // HTTPS (NULL = spento)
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
    uint32_t       mysql_ids;           // id delle connessioni MySQL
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
    long long      n_requests, n_errors, n_rows;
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

// sottostringa senza distinzione tra maiuscole e minuscole (strcasestr non c'è su Windows)
static const char* ci_strstr(const char* h, const char* n) {
    size_t nl = strlen(n);
    for (; *h; h++) if (!strncasecmp(h, n, nl)) return h;
    return nl ? NULL : h;
}

static const char* status_text(int st) {
    switch (st) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return st < 300 ? "OK" : st < 400 ? "Redirect" : st < 500 ? "Client Error" : "Server Error";
    }
}

static bool send_all(sock_t fd, const char* p, size_t n) {
    while (n > 0) {
        int chunk = n > (1u << 30) ? (1 << 30) : (int)n;
        int w = (int)send(fd, p, chunk, SEND_FLAGS);
        if (w <= 0) {
#ifndef _WIN32
            if (w < 0 && errno == EINTR) continue;
#endif
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

// tipi che vale la pena comprimere (testo); le immagini e i video sono già compressi
static bool compressible(const char* ctype) {
    if (!ctype) return true;                               // JSON dell'API
    return !strncmp(ctype, "text/", 5) || strstr(ctype, "json") || strstr(ctype, "javascript") ||
           strstr(ctype, "xml") || strstr(ctype, "svg") || strstr(ctype, "wasm") || strstr(ctype, "font/ttf");
}

#define GZIP_MIN   1024                // corpi più piccoli: la compressione non conviene
#define GZIP_MAX   (8u << 20)          // corpi più grandi: troppa CPU per richiesta

static bool send_response(SvServer* s, sock_t fd, const Request* rq, Response* rs) {
    JsonBuf h = {0};
    const char* body = rs->body.oom ? NULL : rs->body.data;
    size_t blen = rs->body.oom ? 0 : rs->body.len;
    uint8_t* gz = NULL;
    bool gzipped = false;
    if (rq && rq->accept_gzip && !rs->file && blen >= GZIP_MIN && blen <= GZIP_MAX && (rs->status == 200 || rs->status == 404) &&
        compressible(rs->content_type) && !(rs->extra_headers && ci_strstr(rs->extra_headers, "Content-Encoding"))) {
        size_t gl;
        gz = gzip_compress((const uint8_t*)body, blen, &gl);
        if (gz && gl < blen) { body = (const char*)gz; blen = gl; gzipped = true; }
    }
    unsigned long long clen = rs->file ? (unsigned long long)rs->file_len : (unsigned long long)blen;
    jb_printf(&h,
        "HTTP/1.1 %d %s\r\n"
        "Server: SegVault/" SV_VERSION_STR "\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %llu\r\n"
        "Connection: %s\r\n"
        "X-Content-Type-Options: nosniff\r\n",
        rs->status, status_text(rs->status),
        rs->content_type ? rs->content_type : "application/json; charset=utf-8",
        clen, rs->close ? "close" : "keep-alive");
    if (gzipped) jb_lit(&h, "Content-Encoding: gzip\r\n");
    if (gzipped || (rs->content_type && !rs->file && compressible(rs->content_type) && rs->status == 200))
        jb_lit(&h, "Vary: Accept-Encoding\r\n");
    bool own_acao = rs->extra_headers && ci_strstr(rs->extra_headers, "Access-Control-Allow-Origin");
    if (s->cors && !own_acao) {
        // origine ammessa: "*" oppure quella configurata, ripetuta solo se coincide con la richiesta
        const char* allow = !strcmp(s->cors, "*") ? "*" : (rq && !strcmp(rq->origin, s->cors) ? s->cors : NULL);
        if (allow) jb_printf(&h, "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n", allow);
    }
    if (rs->extra_headers) jb_raw(&h, rs->extra_headers, strlen(rs->extra_headers));
    jb_lit(&h, "\r\n");
    bool head_only = (rq && !strcmp(rq->method, "HEAD")) || rs->status == 304;
    // intestazione e corpo piccolo in un solo invio
    if (!h.oom && !head_only && !rs->file && blen > 0 && blen <= 16384) { jb_raw(&h, body, blen); blen = 0; head_only = true; }
    bool ok = !h.oom && send_all(fd, h.data, h.len);
    free(h.data);
    if (ok && !head_only && rs->file) {                     // file statico a pezzi: niente copia intera in memoria
#ifdef _WIN32
        ok = _fseeki64(rs->file, rs->file_off, SEEK_SET) == 0;
#else
        ok = fseeko(rs->file, (off_t)rs->file_off, SEEK_SET) == 0;
#endif
        char chunk[65536];
        long long left = rs->file_len;
        while (ok && left > 0) {
            size_t want = left < (long long)sizeof(chunk) ? (size_t)left : sizeof(chunk);
            size_t got = fread(chunk, 1, want, rs->file);
            if (got == 0) { ok = false; break; }              // file accorciato nel frattempo
            ok = send_all(fd, chunk, got);
            left -= (long long)got;
        }
    } else if (ok && !head_only && blen > 0) ok = send_all(fd, body, blen);
    free(gz);
    return ok;
}

// testo su una riga, accorciato (per il registro)
// testo di una riga di registro (stderr, registro delle richieste, audit): spazi compressi, byte di controllo
// come \xNN (un percorso con %1b[2J non pulisce più il terminale, uno con %0a non inventa righe), e le
// password nascoste: la stringa dopo IDENTIFIED [WITH ...] BY o PASSWORD diventa '***'
static void one_line(char* out, size_t outsz, const char* s) {
    size_t k = 0;
    bool sp = false, redact = false;
    for (; *s && k + 8 < outsz; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalpha(c) && (k == 0 || !isalnum((unsigned char)s[-1]))) {
            if (!strncasecmp(s, "IDENTIFIED", 10) && !isalnum((unsigned char)s[10])) redact = true;
            else if (!strncasecmp(s, "PASSWORD", 8) && !isalnum((unsigned char)s[8])) redact = true;
        }
        if (c == ';') redact = false;
        if (redact && (c == '\'' || c == '"')) {
            out[k++] = (char)c;
            memcpy(out + k, "***", 3);
            k += 3;
            const char* e = s + 1;                        // fine della stringa ('' e \' dentro)
            while (*e) {
                if (*e == '\\' && e[1]) { e += 2; continue; }
                if (*e == (char)c) { if (e[1] == (char)c) { e += 2; continue; } break; }
                e++;
            }
            if (*e) out[k++] = (char)c;
            s = *e ? e : e - 1;
            redact = false;
            sp = false;
            continue;
        }
        if (isspace(c)) { if (k && !sp) out[k++] = ' '; sp = true; }
        else if (c < 0x20 || c == 0x7f) { k += (size_t)snprintf(out + k, outsz - k, "\\x%02x", c); sp = false; }
        else { out[k++] = (char)c; sp = false; }
    }
    if (*s) { memcpy(out + k, "...", 3); k += 3; }
    out[k] = '\0';
}

static void json_error(Response* rs, int status, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
static void json_error(Response* rs, int status, const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    rs->status = status;
    rs->body.len = 0;
    one_line(rs->detail, sizeof(rs->detail), msg);
    jb_lit(&rs->body, "{\"ok\":false,\"error\":{\"message\":");
    jb_str(&rs->body, msg);
    jb_lit(&rs->body, "}}");
}

// ── utilità ─────────────────────────────────────────────────────

static int url_decode(const char* in, size_t n, char* out, size_t outsz, bool plus_space) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (k + 1 >= outsz) return -1;
        char c = in[i];
        if (c == '%' && i + 2 < n + 0 && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char h[3] = { in[i + 1], in[i + 2], 0 };
            c = (char)strtol(h, NULL, 16);
            i += 2;
        } else if (c == '+' && plus_space) c = ' ';
        if (c == '\0') return -1;          // %00: mai accettato
        out[k++] = c;
    }
    out[k] = '\0';
    return (int)k;
}

// valore di un parametro della query string (decodificato); false se manca
static bool query_param(const char* q, const char* name, char* out, size_t outsz) {
    size_t nl = strlen(name);
    while (*q) {
        const char* amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg >= nl && !strncmp(q, name, nl) && (seg == nl || q[nl] == '=')) {
            const char* v = seg == nl ? q + nl : q + nl + 1;
            size_t vl = seg == nl ? 0 : seg - nl - 1;
            return url_decode(v, vl, out, outsz, true) >= 0;
        }
        q += seg + (amp ? 1 : 0);
    }
    return false;
}

// confronto a tempo costante (il token non si indovina misurando i tempi)
static bool secret_equal(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char d = (unsigned char)(la != lb);
    for (size_t i = 0; i < la; i++) d |= (unsigned char)(a[i] ^ b[lb ? i % lb : 0]);
    return d == 0;
}

static bool valid_ident(const char* s) {
    if (!s[0] || strlen(s) > 63) return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_') return false;
    return true;
}

// ── parametri: '?' sostituiti da letterali SQL ──────────────────
// Si salta ciò che il lexer non legge come codice: stringhe ('...' e "..." con '' e \x),
// identificatori tra backtick, commenti -- e /* */.

static bool append_literal(JsonBuf* o, const JsonVal* v, char* err, size_t errsz, int idx) {
    switch (v->type) {
        case JSON_NULL: jb_lit(o, "NULL"); return true;
        case JSON_BOOL: jb_raw(o, v->boolean ? "TRUE" : "FALSE", v->boolean ? 4 : 5); return true;
        case JSON_NUMBER:
            // tra parentesi: "x-?" con -5 diventerebbe "x--5", cioè un commento
            if (v->num_text[0] == '-') { jb_lit(o, "("); jb_raw(o, v->num_text, strlen(v->num_text)); jb_lit(o, ")"); }
            else jb_raw(o, v->num_text, strlen(v->num_text));
            return true;
        case JSON_STRING:
            jb_lit(o, "'");
            for (size_t i = 0; i < v->len; i++) {            // "\u0000": il byte 0 vero, in forma interna (binesc.h)
                char e2[2];
                if (v->str[i] == '\'') jb_lit(o, "''");
                else if (v->str[i] == '\\') jb_lit(o, "\\\\");
                else if (v->str[i] == '\0' || (unsigned char)v->str[i] == SV_BIN_ESC) jb_raw(o, e2, sv_bin_put((uint8_t)v->str[i], e2));
                else jb_raw(o, &v->str[i], 1);
            }
            jb_lit(o, "'");
            return true;
        default:
            snprintf(err, errsz, "params[%d]: only null, booleans, numbers and strings can be bound", idx);
            return false;
    }
}

// params: array -> segnaposto '?' nell'ordine; oggetto -> segnaposto con nome ':nome'
static char* bind_params(const char* sql, const JsonVal* params, char* err, size_t errsz) {
    JsonBuf o = {0};
    bool named = params && params->type == JSON_OBJECT;
    int used = 0, nparams = params && !named ? params->count : 0;
    size_t n = strlen(sql), i = 0;
    while (i < n) {
        char c = sql[i];
        size_t st = i;
        if (c == '\'' || c == '"' || c == '`') {
            i++;
            while (i < n) {
                if (sql[i] == '\\' && c != '`' && i + 1 < n) { i += 2; continue; }
                if (sql[i] == c) { if (i + 1 < n && sql[i + 1] == c) { i += 2; continue; } i++; break; }
                i++;
            }
            jb_raw(&o, sql + st, i - st);
        } else if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') i++;
            jb_raw(&o, sql + st, i - st);
        } else if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            const char* e = strstr(sql + i + 2, "*/");
            i = e ? (size_t)(e - sql) + 2 : n;
            jb_raw(&o, sql + st, i - st);
        } else if (c == ':' && named && i + 1 < n && (isalpha((unsigned char)sql[i + 1]) || sql[i + 1] == '_') &&
                   (i == 0 || (!isalnum((unsigned char)sql[i - 1]) && sql[i - 1] != '_' && sql[i - 1] != ':'))) {
            size_t a = i + 1, b = a;
            while (b < n && (isalnum((unsigned char)sql[b]) || sql[b] == '_')) b++;
            char name[64];
            if (b - a >= sizeof(name)) { snprintf(err, errsz, "parameter name too long"); free(o.data); return NULL; }
            memcpy(name, sql + a, b - a);
            name[b - a] = '\0';
            const JsonVal* v = json_get(params, name);
            if (!v) { snprintf(err, errsz, "missing parameter :%s", name); free(o.data); return NULL; }
            if (!append_literal(&o, v, err, errsz, used)) { free(o.data); return NULL; }
            used++;
            i = b;
        } else if (c == '?') {
            if (named) { snprintf(err, errsz, "use :name placeholders with named parameters"); free(o.data); return NULL; }
            if (used >= nparams) {
                snprintf(err, errsz, "the SQL has more '?' placeholders than params (%d)", nparams);
                free(o.data);
                return NULL;
            }
            if (!append_literal(&o, &params->items[used], err, errsz, used)) { free(o.data); return NULL; }
            used++;
            i++;
        } else {
            while (i < n && sql[i] != '\'' && sql[i] != '"' && sql[i] != '`' && sql[i] != '-' && sql[i] != '/' && sql[i] != '?' && sql[i] != ':') i++;
            if (i == st) i++;
            jb_raw(&o, sql + st, i - st);
        }
    }
    if (!named && used != nparams) {
        snprintf(err, errsz, "%d params given but the SQL has %d '?' placeholders", nparams, used);
        free(o.data);
        return NULL;
    }
    if (o.oom) { snprintf(err, errsz, "out of memory"); free(o.data); return NULL; }
    if (!o.data) return strdup("");
    return o.data;
}

// ── risultati in JSON ───────────────────────────────────────────

// testo che è già un numero JSON valido (così si scrive senza virgolette)
static bool is_json_number(const char* s) {
    const char* p = s;
    if (*p == '-') p++;
    if (*p == '0') p++;
    else if (*p >= '1' && *p <= '9') while (*p >= '0' && *p <= '9') p++;
    else return false;
    if (*p == '.') { p++; if (!isdigit((unsigned char)*p)) return false; while (isdigit((unsigned char)*p)) p++; }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) p++;
    }
    return *p == '\0';
}

// intero oltre 2^53 - 1 (non rappresentabile esattamente in un double di JavaScript)?
static bool beyond_js_int(const char* v) {
    if (*v == '-') v++;
    size_t n = strlen(v);
    for (size_t i = 0; i < n; i++) if (!isdigit((unsigned char)v[i])) return false;
    return n > 16 || (n == 16 && strcmp(v, "9007199254740991") > 0);
}

static void cell_json(JsonBuf* b, const Cell* c, bool big_str) {
    if (c->is_null || c->type == CELL_TYPE_NULL) { jb_lit(b, "null"); return; }
    switch (c->type) {
        case CELL_TYPE_INT:
            if (big_str && beyond_js_int(c->value)) { jb_str(b, c->value); return; }
            if (is_json_number(c->value)) { jb_raw(b, c->value, strlen(c->value)); return; }
            break;
        case CELL_TYPE_FLOAT:
            if (is_json_number(c->value)) { jb_raw(b, c->value, strlen(c->value)); return; }
            break;
        case CELL_TYPE_BOOL:
            if (!strcmp(c->value, "1") || !strcasecmp(c->value, "true"))  { jb_lit(b, "true");  return; }
            if (!strcmp(c->value, "0") || !strcasecmp(c->value, "false")) { jb_lit(b, "false"); return; }
            break;
        default: break;
    }
    size_t n = strlen(c->value);
    if (sv_bin_has(c->value, n)) {                         // byte veri: 0x00 diventa \u0000
        char* d = malloc(n);
        if (d) { size_t dl = sv_bin_decode(c->value, n, d); jb_strn(b, d, dl); free(d); return; }
    }
    jb_strn(b, c->value, n);
}

// forma dei risultati di /query
typedef struct {
    bool        objects;     // righe come oggetti {"col": v} invece di array
    bool        big_str;     // "big_ints": "string": interi oltre 2^53 come stringhe
    long long   max_rows;    // > 0: al massimo tante righe, il resto in un cursore ("next")
    SvServer*   s;           // per i cursori
    const char* user;
} JsonOpts;

static void qcursor_drop(struct QCursor* c) { db_result_free(c->r); memset(c, 0, sizeof(*c)); }

// righe [start, end) di r; se end < num_rows e cursor_id: il resto resta nel cursore cursor_id
static void result_page(JsonBuf* b, const QueryResult* r, int start, int end, bool objects, bool big_str, const char* cursor_id) {
    jb_lit(b, "{");
    if (r->num_cols > 0) {
        jb_lit(b, "\"columns\":[");
        for (int j = 0; j < r->num_cols; j++) {
            jb_raw(b, j ? ",{\"name\":" : "{\"name\":", j ? 9 : 8);
            jb_str(b, r->col_names[j]);
            jb_lit(b, ",\"type\":");
            jb_str(b, r->col_types && r->col_types[j] ? r->col_types[j] : "");
            jb_lit(b, "}");
        }
        jb_lit(b, "],\"rows\":[");
        for (int i = start; i < end && !b->oom; i++) {
            const Row* row = &r->rows[i];
            if (i > start) jb_lit(b, ",");
            jb_raw(b, objects ? "{" : "[", 1);
            for (int j = 0; j < row->num_cells && j < r->num_cols; j++) {
                if (j) jb_lit(b, ",");
                if (objects) { jb_str(b, r->col_names[j]); jb_lit(b, ":"); }
                cell_json(b, &row->cells[j], big_str);
            }
            jb_raw(b, objects ? "}" : "]", 1);
        }
        jb_printf(b, "],\"row_count\":%d", end - start);
        if (cursor_id) jb_printf(b, ",\"next\":\"%s\",\"rows_left\":%d", cursor_id, r->num_rows - end);
    } else {
        jb_printf(b, "\"rows_affected\":%lld", r->rows_affected);
        if (r->last_insert_id > 0) jb_printf(b, ",\"last_insert_id\":%lld", r->last_insert_id);
    }
    jb_printf(b, ",\"time_ms\":%.3f}", r->exec_time_ms);
}

// un risultato di /query. true = r è passato a un cursore (chi chiama non lo libera)
static bool result_json(JsonBuf* b, QueryResult* r, const JsonOpts* jo) {
    int end = r->num_rows;
    if (jo->max_rows > 0 && r->num_cols > 0 && (long long)r->num_rows > jo->max_rows && jo->s) end = (int)jo->max_rows;
    if (end == r->num_rows) { result_page(b, r, 0, end, jo->objects, jo->big_str, NULL); return false; }
    SvServer* s = jo->s;
    char id[40];
    if (!sv_random_token(id, 16)) { result_page(b, r, 0, r->num_rows, jo->objects, jo->big_str, NULL); return false; }
    double now = now_ms();
    mx_lock(&s->conn_mx);
    int slot = -1, oldest = 0;
    for (int i = 0; i < QCURSORS; i++) {
        if (s->cursors[i].r && now - s->cursors[i].last > QCURSOR_IDLE_MS) qcursor_drop(&s->cursors[i]);
        if (!s->cursors[i].r && slot < 0) slot = i;
        if (s->cursors[i].last < s->cursors[oldest].last) oldest = i;
    }
    if (slot < 0) { qcursor_drop(&s->cursors[oldest]); slot = oldest; }   // tutti occupati: si perde il più vecchio
    struct QCursor* c = &s->cursors[slot];
    snprintf(c->id, sizeof(c->id), "%s", id);
    snprintf(c->user, sizeof(c->user), "%s", jo->user ? jo->user : "");
    c->r = r;
    c->pos = end;
    c->last = now;
    c->objects = jo->objects;
    c->big_str = jo->big_str;
    mx_unlock(&s->conn_mx);
    // r appartiene al cursore ma nessuno lo tocca finché questa richiesta non finisce: chi lo legge deve
    // conoscere l'id, che il client riceve solo con questa risposta
    result_page(b, r, 0, end, jo->objects, jo->big_str, id);
    return true;
}

// {"cursor": "...", "max_rows": n}: la pagina seguente di un risultato (senza toccare il motore)
static void handle_cursor(SvServer* s, Response* rs, const char* id, long long max_rows, const char* user) {
    double t0 = now_ms();
    mx_lock(&s->conn_mx);
    struct QCursor* c = NULL;
    for (int i = 0; i < QCURSORS && !c; i++)
        if (s->cursors[i].r && secret_equal(s->cursors[i].id, id) && now_ms() - s->cursors[i].last <= QCURSOR_IDLE_MS) c = &s->cursors[i];
    if (!c || strcmp(c->user, user ? user : "")) {
        mx_unlock(&s->conn_mx);
        json_error(rs, 404, "cursor not found or expired (cursors last 5 minutes after their last page)");
        return;
    }
    // la pagina si scrive tenendo il cursore (conn_mx): un'altra richiesta con lo stesso id aspetta
    QueryResult* r = c->r;
    int start = c->pos;
    int end = max_rows > 0 && (long long)(r->num_rows - start) > max_rows ? start + (int)max_rows : r->num_rows;
    JsonBuf* b = &rs->body;
    jb_lit(b, "{\"ok\":true,\"results\":[");
    result_page(b, r, start, end, c->objects, c->big_str, end < r->num_rows ? c->id : NULL);
    rs->rows += end - start;
    if (end < r->num_rows) { c->pos = end; c->last = now_ms(); }
    else qcursor_drop(c);
    mx_unlock(&s->conn_mx);
    jb_printf(b, "],\"time_ms\":%.3f}", now_ms() - t0);
    rs->status = 200;
    if (b->oom) json_error(rs, 500, "result too large for memory");
}

static int line_of(const char* s, int pos) {
    int line = 1;
    for (int i = 0; i < pos && s[i]; i++) if (s[i] == '\n') line++;
    return line;
}

static bool in_transaction(void) {
    SessionInfo* si = db_session_info();
    bool r = si && si->in_transaction;
    db_session_free(si);
    return r;
}

// il motore è occupato da questa richiesta: il watchdog (sv_server_run) la può interrompere
static void exec_begin(SvServer* s) {
    mx_lock(&s->exec_mx);
    mx_lock(&s->conn_mx);
    s->exec_since = now_ms();
    s->timed_out = false;
    mx_unlock(&s->conn_mx);
}

static bool exec_timed_out(SvServer* s) {
    mx_lock(&s->conn_mx);
    bool t = s->timed_out;
    mx_unlock(&s->conn_mx);
    return t;
}

static void exec_end(SvServer* s) {
    mx_lock(&s->conn_mx);
    s->exec_since = 0;
    if (s->timed_out) db_clear_cancel();
    s->timed_out = false;
    mx_unlock(&s->conn_mx);
    mx_unlock(&s->exec_mx);
}

// il motore per una funzione interna del server (endpoint salvati): una sessione temporanea, così la
// sessione predefinita (l'editor della GUI, che lavora insieme al server) non cambia database
static DbSession* engine_enter(SvServer* s) {
    mx_lock(&s->exec_mx);
    DbSession* t = db_session_new_temp();
    if (t && !db_session_enter(t)) { db_session_end(t); t = NULL; }
    return t;
}

static void engine_leave(SvServer* s, DbSession* t) {
    if (t) { db_session_leave(t); db_session_end(t); }
    mx_unlock(&s->exec_mx);
}

// un'altra sessione tiene un lock che serve a questa richiesta (vedi db_set_lock_wait_hooks): mentre il
// motore aspetta il rilascio, il turno sul motore passa agli altri, poi si riprende
static void lock_wait_leave(void* ud) { exec_end((SvServer*)ud); }
static void lock_wait_enter(void* ud) { exec_begin((SvServer*)ud); }

// ── POST /api/v1/query ──────────────────────────────────────────

// ── sessioni ────────────────────────────────────────────────────

// chiude le sessioni inattive e annulla le transazioni ferme (con exec_mx preso)
static void expire_sessions(SvServer* s) {
    double now = now_ms();
    for (int i = 0; i < SV_MAX_SESSIONS; i++) {
        SvSess* x = &s->sess[i];
        if (!x->db) continue;
        double idle = now - x->last_ms;
        if (idle > SESSION_IDLE_MS || (db_session_in_transaction(x->db) && idle > TX_IDLE_MS)) {
            db_session_end(x->db);
            memset(x, 0, sizeof(*x));
        }
    }
}

// (con exec_mx preso dal chiamante oppure no: si prende qui per la ricerca)
static SvSess* find_session(SvServer* s, const char* id) {
    mx_lock(&s->exec_mx);
    SvSess* r = NULL;
    for (int i = 0; i < SV_MAX_SESSIONS && !r; i++)
        if (s->sess[i].db && secret_equal(s->sess[i].id, id)) r = &s->sess[i];
    mx_unlock(&s->exec_mx);
    return r;
}

// Le sessioni ferme (e le loro transazioni, con i lock) si chiudono ogni secondo anche senza richieste HTTP
// (CR-M10: prima solo la richiesta successiva all'API lo faceva, e un client MySQL in attesa del lock non la manda).
// Thread a parte: db_session_end può aspettare il motore, il ciclo che accetta le connessioni no
#ifdef _WIN32
static DWORD WINAPI reaper_main(LPVOID arg)
#else
static void* reaper_main(void* arg)
#endif
{
    SvServer* s = arg;
    while (!s->stop) {
        for (int i = 0; i < 10 && !s->stop; i++) sleep_ms(100);
        if (s->stop) break;
        mx_lock(&s->exec_mx);
        expire_sessions(s);
        mx_unlock(&s->exec_mx);
    }
    return 0;
}

static void reaper_start(SvServer* s) {
#ifdef _WIN32
    s->reaper = CreateThread(NULL, 0, reaper_main, s, 0, NULL);
    s->reaper_on = s->reaper != NULL;
#else
    s->reaper_on = pthread_create(&s->reaper, NULL, reaper_main, s) == 0;
#endif
}

static void reaper_join(SvServer* s) {
    if (!s->reaper_on) return;
    s->stop = 1;
#ifdef _WIN32
    WaitForSingleObject(s->reaper, INFINITE);
    CloseHandle(s->reaper);
#else
    pthread_join(s->reaper, NULL);
#endif
    s->reaper_on = false;
}

// POST /api/v1/sessions (nuova) | DELETE /api/v1/sessions/ID (chiusa, transazione annullata)
static void handle_sessions(SvServer* s, Request* rq, Response* rs, const char* rest) {
    if (!strcmp(rq->method, "POST") && !rest[0]) {
        mx_lock(&s->exec_mx);
        expire_sessions(s);
        SvSess* x = NULL;
        for (int i = 0; i < SV_MAX_SESSIONS && !x; i++) if (!s->sess[i].db) x = &s->sess[i];
        if (x && sv_random_token(x->id, 16) && (x->db = db_session_new())) {
            snprintf(x->user, sizeof(x->user), "%s", rq->user);
            x->last_ms = now_ms();
            rs->status = 200;
            jb_printf(&rs->body, "{\"ok\":true,\"session\":\"%s\",\"idle_timeout_s\":%d,\"transaction_idle_timeout_s\":%d}",
                      x->id, SESSION_IDLE_MS / 1000, TX_IDLE_MS / 1000);
        } else {
            if (x) memset(x, 0, sizeof(*x));
            json_error(rs, 503, "too many open sessions (max %d): close some with DELETE", SV_MAX_SESSIONS);
        }
        mx_unlock(&s->exec_mx);
        return;
    }
    if (!strcmp(rq->method, "DELETE") && rest[0] == '/' && rest[1]) {
        SvSess* x = find_session(s, rest + 1);
        if (!x || strcmp(x->user, rq->user)) { json_error(rs, 404, "session not found"); return; }
        mx_lock(&s->exec_mx);
        db_session_end(x->db);                   // una transazione aperta viene annullata
        memset(x, 0, sizeof(*x));
        mx_unlock(&s->exec_mx);
        rs->status = 200;
        jb_lit(&rs->body, "{\"ok\":true}");
        return;
    }
    json_error(rs, 405, "use POST /api/v1/sessions or DELETE /api/v1/sessions/ID");
}

// tutti gli statement cominciano con SELECT o WITH (dopo spazi e commenti)? Il motore lo ricontrolla
static bool reads_only(const char* script, const SqlRange* ranges, int n) {
    int any = 0;
    for (int k = 0; k < n; k++) {
        if (!ranges[k].has_code) continue;
        const char* p = script + ranges[k].code_start;
        while (isspace((unsigned char)*p)) p++;
        if (strncasecmp(p, "SELECT", 6) && strncasecmp(p, "WITH", 4)) return false;
        char c = p[toupper((unsigned char)p[0]) == 'S' ? 6 : 4];
        if (isalnum((unsigned char)c) || c == '_') return false;
        any++;
    }
    return any > 0;
}

// registro di audit: una riga per ogni istruzione che può cambiare qualcosa (anche se fallisce)
//   2026-11-11 17:20:01  127.0.0.1  anna  shop  ok 3 rows  INSERT INTO ...
static void audit_stmt(SvServer* s, const Response* rs, const char* user, const char* stmt, const QueryResult* r) {
    if (!s->audit) return;
    const char* p = stmt;
    while (isspace((unsigned char)*p)) p++;
    // le letture pure non vanno nel registro; il tipo lo decide il parser (P2.7), non la prima parola
    if (r && r->success && db_statement_is_read(p)) return;
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char when[32], text[1024];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tmv);
    one_line(text, sizeof(text), p);
    const char* db = db_current_database();
    if (r && r->success)
        fprintf(s->audit, "%s  %s  %s  %s  ok %lld rows  %s\n", when, rs->client[0] ? rs->client : "-", user && user[0] ? user : "root",
                db && db[0] ? db : "-", r->rows_affected, text);
    else {
        char e[200];
        one_line(e, sizeof(e), r ? r->error : "out of memory");
        fprintf(s->audit, "%s  %s  %s  %s  ERROR %s  %s\n", when, rs->client[0] ? rs->client : "-", user && user[0] ? user : "root",
                db && db[0] ? db : "-", e, text);
    }
    fflush(s->audit);
    s->audit_dirty = true;
}

// il registro di audit su disco al massimo un secondo dopo l'ultima riga (P2.7): fsync dal ciclo di
// accept, solo se exec_mx è libero (mai in attesa dietro un'istruzione lunga)
static void audit_sync_tick(SvServer* s) {
    if (!s->audit || now_ms() - s->audit_synced_ms < 1000) return;
    if (!mx_trylock(&s->exec_mx)) return;
    if (s->audit_dirty) {
        fflush(s->audit);
#ifdef _WIN32
        _commit(_fileno(s->audit));
#else
        if (fsync(fileno(s->audit)) != 0) {}
#endif
        s->audit_dirty = false;
    }
    mx_unlock(&s->exec_mx);
    s->audit_synced_ms = now_ms();
}

// esegue lo script (già con i parametri) nel database indicato e scrive la risposta;
// sql_for_log: il testo originale, con i segnaposto, per il registro. Libera script.
static void run_script(SvServer* s, Response* rs, char* script, const char* sql_for_log, const char* dbname,
                       bool want_tx, const JsonOpts* jo, const char* user, SvSess* ss) {
    int len = (int)strlen(script), cap = 64, nst;
    SqlRange* ranges = NULL;
    for (;;) {                                  // quanti statement: si raddoppia finché bastano
        free(ranges);
        ranges = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!ranges) { free(script); json_error(rs, 500, "out of memory"); return; }
        nst = sql_split(script, len, ranges, cap);
        if (nst < cap) break;
        cap *= 2;
    }

    double t0 = now_ms();
    one_line(rs->detail, sizeof(rs->detail), sql_for_log);   // con i '?': i valori dei parametri non finiscono nel registro
    JsonBuf res = {0}, *b = &res;               // i risultati; la risposta si compone alla fine
    bool failed = false, first = true;
    char errmsg[1100] = "";
    int err_stmt = -1, err_line = 0, err_col = 0;
    const char* warning = NULL;
    bool session_tx = false;
    // solo SELECT, senza sessione né transazione: in parallelo con le altre letture
    bool parallel = !ss && !want_tx && reads_only(script, ranges, nst);
    if (parallel) {
        int idx = 0;
        for (int k = 0; k < nst; k++) {
            if (!ranges[k].has_code) continue;
            int a = ranges[k].code_start, e = ranges[k].end;
            char saved = script[e];
            script[e] = '\0';
            bool refused = false;
            QueryResult* r = db_execute_readonly(script + a, dbname, user, s->cfg.timeout_ms, &refused);
            script[e] = saved;
            if (refused) { parallel = false; break; }   // la via normale rifà tutto (sono solo letture)
            if (!r->success) {
                failed = true;
                err_stmt = idx;
                if (strstr(r->error, "time limit")) snprintf(errmsg, sizeof(errmsg), "the request took longer than %d ms and was stopped", s->cfg.timeout_ms);
                else snprintf(errmsg, sizeof(errmsg), "%s", r->error);
                err_line = r->error_line > 0 ? line_of(script, a) + r->error_line - 1 : line_of(script, a);
                if (r->error_line > 0) err_col = r->error_col;
                db_result_free(r);
                break;
            }
            if (!first) jb_lit(b, ",");
            first = false;
            int nr = r->num_rows;
            if (!result_json(b, r, jo)) db_result_free(r);
            rs->rows += jo->max_rows > 0 && nr > jo->max_rows ? jo->max_rows : nr;
            idx++;
        }
        if (!parallel) {                        // si ricomincia per la via normale
            free(res.data);
            memset(&res, 0, sizeof(res));
            failed = false; first = true; errmsg[0] = '\0'; err_stmt = -1; err_line = err_col = 0;
            rs->rows = 0;
        }
    }
    if (!parallel) {
    exec_begin(s);
    expire_sessions(s);
    // senza sessione la richiesta ha una sessione sua (transazione e lock propri), chiusa alla fine
    DbSession* tmp = ss ? NULL : db_session_new_temp();
    DbSession* ds = ss ? ss->db : tmp;
    if (!ss && !tmp) { exec_end(s); free(ranges); free(script); json_error(rs, 500, "out of memory"); return; }
    // un'altra sessione è dentro il motore: si dorme finché esce (nessun polling), al massimo SESSION_WAIT_MS
    for (double w0 = now_ms();;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter(ds)) break;
        exec_end(s);
        if (now_ms() - w0 >= SESSION_WAIT_MS) {
            free(ranges);
            free(script);
            if (tmp) db_session_end(tmp);
            json_error(rs, 409, "the engine is busy: retry");
            return;
        }
        db_session_wait(seq, 200);
        exec_begin(s);
        expire_sessions(s);
    }
    // permessi dell'utente della richiesta (vuoto = root), solo per gli statement di questa richiesta
    if (!db_set_user(user)) {
        db_session_leave(ds);
        if (tmp) db_session_end(tmp);
        exec_end(s);
        free(ranges);
        free(script);
        json_error(rs, 401, "user '%s' no longer exists", user ? user : "");
        return;
    }
    // il database corrente si ripristina alla fine: una richiesta non cambia quello delle successive
    char prev_db[128] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev_db, sizeof(prev_db), "%s", cur);


    if (dbname[0]) {
        char use[96];
        snprintf(use, sizeof(use), "USE %.63s", dbname);       // valid_ident: al massimo 63 caratteri
        QueryResult* r = db_execute(use);
        if (!r || !r->success) {
            failed = true;
            snprintf(errmsg, sizeof(errmsg), "%s", r ? r->error : "out of memory");
        }
        db_result_free(r);
    }
    if (!failed && want_tx && !db_begin()) {
        failed = true;
        snprintf(errmsg, sizeof(errmsg), "cannot start a transaction");
    }
    int idx = 0;
    for (int k = 0; !failed && k < nst; k++) {
        if (!ranges[k].has_code) continue;
        int a = ranges[k].code_start, e = ranges[k].end;
        char saved = script[e];
        script[e] = '\0';
        QueryResult* r = db_execute(script + a);
        audit_stmt(s, rs, user, script + a, r);
        script[e] = saved;
        bool timeout = exec_timed_out(s);
        if (!r || !r->success || timeout) {
            failed = true;
            err_stmt = idx;
            if (timeout) snprintf(errmsg, sizeof(errmsg), "the request took longer than %d ms and was stopped", s->cfg.timeout_ms);
            else snprintf(errmsg, sizeof(errmsg), "%s", r ? r->error : "out of memory");
            if (r && r->error_line > 0) { err_line = line_of(script, a) + r->error_line - 1; err_col = r->error_col; }
            else err_line = line_of(script, a);
        } else {
            if (!first) jb_lit(b, ",");
            first = false;
            int nr = r->num_rows;
            if (result_json(b, r, jo)) r = NULL;                // passato a un cursore
            rs->rows += jo->max_rows > 0 && nr > jo->max_rows ? jo->max_rows : nr;
        }
        db_result_free(r);
        idx++;
    }
    if (want_tx) {
        if (failed) { if (in_transaction()) db_rollback(); }
        else if (!db_commit()) { failed = true; snprintf(errmsg, sizeof(errmsg), "COMMIT failed"); }
    }
    if (ss) {                                   // la sessione conserva database e transazione
        session_tx = in_transaction();
        db_session_leave(ss->db);
        ss->last_ms = now_ms();
        prev_db[0] = '\0';
    } else if (in_transaction()) {              // BEGIN senza COMMIT: la richiesta è un'unità chiusa
        db_rollback();
        warning = failed ? "the open transaction was rolled back"
                         : "a transaction was left open and has been rolled back (end it with COMMIT)";
    }
    db_set_user(NULL);
    if (tmp) {                                  // la sessione della richiesta finisce qui (lock compresi)
        // come prima delle sessioni temporanee: senza un database corrente, il primo USE resta
        char keep[128] = "";
        const char* now_db = db_current_database();
        if (!prev_db[0] && now_db) snprintf(keep, sizeof(keep), "%s", now_db);
        db_session_leave(tmp);
        db_session_end(tmp);
        prev_db[0] = '\0';
        if (keep[0] && !db_current_database()) {
            char use[160];
            snprintf(use, sizeof(use), "USE %s", keep);
            db_result_free(db_execute(use));
        }
    }
    cur = db_current_database();
    if (prev_db[0] && (!cur || strcmp(cur, prev_db))) {
        char use[160];
        snprintf(use, sizeof(use), "USE %s", prev_db);
        db_result_free(db_execute(use));        // fallisce solo se il database è stato eliminato
    }
    exec_end(s);
    }

    b = &rs->body;
    jb_raw(b, failed ? "{\"ok\":false,\"results\":[" : "{\"ok\":true,\"results\":[", failed ? 23 : 22);
    if (res.data) jb_raw(b, res.data, res.len);
    if (res.oom) b->oom = true;
    free(res.data);
    jb_lit(b, "]");
    if (failed) {
        one_line(rs->detail, sizeof(rs->detail), errmsg);
        jb_lit(b, ",\"error\":{\"message\":");
        jb_str(b, errmsg);
        if (err_stmt >= 0) jb_printf(b, ",\"statement\":%d,\"line\":%d", err_stmt, err_line);
        if (err_stmt >= 0 && err_col > 0) jb_printf(b, ",\"column\":%d", err_col);
        jb_lit(b, "}");
    }
    if (warning) { jb_lit(b, ",\"warning\":"); jb_str(b, warning); }
    if (ss) jb_printf(b, ",\"session\":{\"id\":\"%s\",\"in_transaction\":%s}", ss->id, session_tx ? "true" : "false");
    jb_printf(b, ",\"time_ms\":%.3f}", now_ms() - t0);
    rs->status = failed ? 400 : 200;
    if (b->oom) json_error(rs, 500, "result too large for memory");
    free(ranges);
    free(script);
}

// legge una richiesta /query (JSON o SQL puro); false = errore già scritto in rs.
// *root riceve l'albero JSON (lo libera chi chiama, anche in caso di errore)
static bool read_query_request(SvServer* s, Request* rq, Response* rs, JsonVal** root, const char** sql,
                               char* dbname, size_t dbn, const JsonVal** params, bool* want_tx, JsonOpts* jo,
                               char* cursor, size_t curn) {
    bool* objects = &jo->objects;
    cursor[0] = '\0';
    char err[512];
    char ct[256];
    snprintf(ct, sizeof(ct), "%s", rq->content_type);
    for (char* p = ct; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strncmp(ct, "text/plain", 10) || !strncmp(ct, "application/sql", 15)) {
        // corpo = SQL; database e formato nella query string
        *sql = rq->body;
        query_param(rq->query, "database", dbname, dbn);
        char f[32];
        if (query_param(rq->query, "rows", f, sizeof(f))) *objects = !strcmp(f, "objects");
        if (query_param(rq->query, "max_rows", f, sizeof(f))) jo->max_rows = atoll(f);
        if (query_param(rq->query, "big_ints", f, sizeof(f))) jo->big_str = !strcmp(f, "string");
        query_param(rq->query, "cursor", cursor, curn);
        if (cursor[0]) return true;
    } else if (!ct[0] || !strncmp(ct, "application/json", 16)) {
        *root = json_parse(rq->body, rq->body_len, err, sizeof(err));
        if (!*root) { json_error(rs, 400, "invalid JSON: %s", err); return false; }
        if ((*root)->type != JSON_OBJECT) { json_error(rs, 400, "the body must be a JSON object"); return false; }
        const JsonVal* v = json_get(*root, "max_rows");
        if (v && v->type == JSON_NUMBER) jo->max_rows = (long long)v->number;
        else if (v && v->type != JSON_NULL) { json_error(rs, 400, "\"max_rows\" must be a number"); return false; }
        v = json_get(*root, "big_ints");
        if (v && v->type == JSON_STRING) jo->big_str = !strcmp(v->str, "string");
        v = json_get(*root, "cursor");
        if (v && v->type == JSON_STRING) { snprintf(cursor, curn, "%s", v->str); return true; }
        v = json_get(*root, "sql");
        if (!v || v->type != JSON_STRING) { json_error(rs, 400, "missing \"sql\" (string)"); return false; }
        if (memchr(v->str, '\0', v->len)) { json_error(rs, 400, "\"sql\" cannot contain NUL characters"); return false; }
        *sql = v->str;
        v = json_get(*root, "database");
        if (v && v->type == JSON_STRING) snprintf(dbname, dbn, "%s", v->str);
        else if (v && v->type != JSON_NULL) { json_error(rs, 400, "\"database\" must be a string"); return false; }
        *params = json_get(*root, "params");
        if (*params && (*params)->type == JSON_NULL) *params = NULL;
        if (*params && (*params)->type != JSON_ARRAY) { json_error(rs, 400, "\"params\" must be an array"); return false; }
        if (*params && (*params)->count > MAX_PARAMS) { json_error(rs, 400, "too many params (max %d)", MAX_PARAMS); return false; }
        v = json_get(*root, "transaction");
        *want_tx = v && v->type == JSON_BOOL && v->boolean;
        v = json_get(*root, "rows");
        if (v && v->type == JSON_STRING) *objects = !strcmp(v->str, "objects");
    } else {
        json_error(rs, 415, "use Content-Type application/json or text/plain");
        return false;
    }
    if (!dbname[0] && s->default_db) snprintf(dbname, dbn, "%s", s->default_db);
    if (dbname[0] && !valid_ident(dbname)) { json_error(rs, 400, "invalid database name"); return false; }
    return true;
}

static void handle_query(SvServer* s, Request* rq, Response* rs) {
    JsonVal* root = NULL;
    const char* sql = NULL;
    const JsonVal* params = NULL;
    char dbname[128] = "", cursor[64];
    bool want_tx = false;
    JsonOpts jo = { .s = s, .user = rq->user };
    if (read_query_request(s, rq, rs, &root, &sql, dbname, sizeof(dbname), &params, &want_tx, &jo, cursor, sizeof(cursor))) {
        if (jo.max_rows < 0) { json_free(root); json_error(rs, 400, "\"max_rows\" must be positive"); return; }
        if (cursor[0]) { handle_cursor(s, rs, cursor, jo.max_rows, rq->user); json_free(root); return; }
        char err[512];
        char* script = bind_params(sql, params, err, sizeof(err));
        if (!script) json_error(rs, 400, "%s", err);
        else {
            SvSess* ss = NULL;
            if (rq->session[0]) {
                ss = find_session(s, rq->session);
                if (!ss) { free(script); json_free(root); json_error(rs, 404, "session not found or expired: create one with POST /api/v1/sessions"); return; }
                if (strcmp(ss->user, rq->user)) { free(script); json_free(root); json_error(rs, 403, "this session belongs to another user"); return; }
            }
            run_script(s, rs, script, sql, dbname, want_tx, &jo, rq->user, ss);   // libera script
        }
    }
    json_free(root);
}

// ── endpoint salvati: /api/v1/endpoints[/nome] ──────────────────
// Una query con un nome, salvata nella tabella api_endpoints del database:
//   CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, sql TEXT NOT NULL,
//                               access VARCHAR(10) NOT NULL DEFAULT 'token', description VARCHAR(200));
// GET / POST /api/v1/endpoints/nome?database=db&param=valore esegue lo SQL legando i :param
// (dalla query string o da un oggetto JSON nel corpo). access = 'public': chiamabile senza token e
// da qualsiasi sito (per una pagina pubblica); 'token': come il resto dell'API.

#define ENDPOINTS_TABLE "api_endpoints"

// 1 = trovato, 0 = non esiste (o manca la tabella), -1 = errore (database inesistente, ...)
static int endpoint_lookup(SvServer* s, const char* db, const char* name, char** sql_out, bool* is_public,
                           char* runas, size_t runas_n, char* err, size_t errn) {
    *sql_out = NULL;
    *is_public = false;
    runas[0] = '\0';
    DbSession* es = engine_enter(s);
    char prev[128] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    char q[300];
    snprintf(q, sizeof(q), "USE %.63s", db);
    QueryResult* r = db_execute(q);
    int found = -1;
    if (!r || !r->success) snprintf(err, errn, "database '%.63s' not found", db);
    else {
        db_result_free(r);
        // definer (dalla 1.3): chi ha salvato la riga, scritto dal motore; le tabelle di prima non l'hanno
        snprintf(q, sizeof(q), "SELECT `sql`, `access`, `definer` FROM " ENDPOINTS_TABLE " WHERE `name` = '%.63s'", name);
        r = db_execute(q);
        if (!r || !r->success) {
            db_result_free(r);
            snprintf(q, sizeof(q), "SELECT `sql`, `access`, NULL FROM " ENDPOINTS_TABLE " WHERE `name` = '%.63s'", name);
            r = db_execute(q);
        }
        if (!r || !r->success) found = 0;                       // nessuna tabella api_endpoints
        else if (r->num_rows == 0) found = 0;
        else {
            const Cell* c = r->rows[0].cells;
            bool pub = !c[1].is_null && !strcasecmp(c[1].value, "public"), may_public = false;
            // con i permessi di chi l'ha salvato, mai più di quelli
            if (!db_endpoint_runas(db, c[2].is_null ? NULL : c[2].value, runas, runas_n, &may_public, err, errn)) found = -2;
            else {
                found = 1;
                *sql_out = strdup(c[0].is_null ? "" : c[0].value);
                *is_public = pub && may_public;               // pubblico solo se salvato da un amministratore
            }
        }
    }
    db_result_free(r);
    cur = db_current_database();
    if (prev[0] && (!cur || strcmp(cur, prev))) { snprintf(q, sizeof(q), "USE %.63s", prev); db_result_free(db_execute(q)); }
    engine_leave(s, es);
    return found;
}

// la chiave è già nell'oggetto JSON in costruzione? (vale la prima occorrenza)
static bool seen_key(const JsonBuf* j, const char* key) {
    JsonBuf k = {0};
    jb_str(&k, key);
    jb_lit(&k, ":");
    bool seen = j->data && k.data && strstr(j->data, k.data) != NULL;
    free(k.data);
    return seen;
}

// parametri dalla query string ("max=10&nome=pane", tranne database e rows): numeri come numeri
static JsonVal* query_params_json(const char* q) {
    JsonBuf j = {0};
    jb_lit(&j, "{");
    int n = 0;
    while (*q) {
        const char* amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        const char* eq = memchr(q, '=', seg);
        char key[128], val[2048];
        if (eq && url_decode(q, (size_t)(eq - q), key, sizeof(key), true) > 0 &&
            url_decode(eq + 1, seg - (size_t)(eq - q) - 1, val, sizeof(val), true) >= 0 &&
            strcmp(key, "database") && strcmp(key, "rows") && strcmp(key, "max_rows") && strcmp(key, "big_ints") &&
            !seen_key(&j, key)) {
            if (n++) jb_lit(&j, ",");
            jb_str(&j, key);
            jb_lit(&j, ":");
            if (is_json_number(val)) jb_raw(&j, val, strlen(val));
            else jb_str(&j, val);
        }
        q += seg + (amp ? 1 : 0);
    }
    jb_lit(&j, "}");
    char err[64];
    JsonVal* v = j.oom ? NULL : json_parse(j.data, j.len, err, sizeof(err));
    free(j.data);
    return v;
}

static void handle_endpoint(SvServer* s, Request* rq, Response* rs, const char* name, const char* db, const char* sql,
                            const char* runas) {
    char err[512];
    JsonVal* params = NULL;
    bool objects = true;
    char f[32];
    if (query_param(rq->query, "rows", f, sizeof(f))) objects = strcmp(f, "arrays") != 0;
    if (!strcmp(rq->method, "POST") && rq->body_len > 0) {
        params = json_parse(rq->body, rq->body_len, err, sizeof(err));
        if (!params) { json_error(rs, 400, "invalid JSON: %s", err); return; }
        if (params->type != JSON_OBJECT) { json_free(params); json_error(rs, 400, "the body must be a JSON object of parameters"); return; }
    } else {
        params = query_params_json(rq->query);
        if (!params) { json_error(rs, 400, "invalid parameters"); return; }
    }
    char* script = bind_params(sql, params, err, sizeof(err));
    json_free(params);
    if (!script) { json_error(rs, 400, "endpoint '%s': %s", name, err); return; }
    char label[200];
    snprintf(label, sizeof(label), "endpoint %.60s: %.120s", name, sql);
    JsonOpts jo = { .objects = objects, .s = s, .user = rq->user };
    char f2[32];
    if (query_param(rq->query, "max_rows", f2, sizeof(f2))) jo.max_rows = atoll(f2);
    if (query_param(rq->query, "big_ints", f2, sizeof(f2))) jo.big_str = !strcmp(f2, "string");
    if (jo.max_rows < 0) jo.max_rows = 0;
    run_script(s, rs, script, label, db, true, &jo, runas[0] ? runas : NULL, NULL);   // sempre atomico; con i permessi di chi l'ha salvato
}

static void handle_endpoint_list(SvServer* s, Request* rq, Response* rs, const char* db) {
    DbSession* es = engine_enter(s);
    char prev[128] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    char q[200];
    snprintf(q, sizeof(q), "USE %.63s", db);
    QueryResult* r = db_execute(q);
    if (!r || !r->success) { db_result_free(r); r = NULL; json_error(rs, 404, "database '%s' not found", db); }
    else {
        db_result_free(r);
        r = db_execute("SELECT `name`, `access`, `sql`, `description` FROM " ENDPOINTS_TABLE " ORDER BY `name`");
        JsonBuf* b = &rs->body;
        rs->status = 200;
        jb_lit(b, "{\"ok\":true,\"database\":");
        jb_str(b, db);
        jb_lit(b, ",\"endpoints\":[");
        for (int i = 0; r && r->success && i < r->num_rows; i++) {
            const Cell* c = r->rows[i].cells;
            if (i) jb_lit(b, ",");
            jb_lit(b, "{\"name\":"); jb_str(b, c[0].value);
            jb_lit(b, ",\"access\":"); jb_str(b, c[1].is_null ? "token" : c[1].value);
            jb_lit(b, ",\"sql\":"); jb_str(b, c[2].is_null ? "" : c[2].value);
            jb_lit(b, ",\"description\":"); if (c[3].is_null) jb_lit(b, "null"); else jb_str(b, c[3].value);
            jb_lit(b, "}");
        }
        jb_lit(b, "]}");
    }
    db_result_free(r);
    cur = db_current_database();
    if (prev[0] && (!cur || strcmp(cur, prev))) { snprintf(q, sizeof(q), "USE %.63s", prev); db_result_free(db_execute(q)); }
    engine_leave(s, es);
    (void)rq;
}

// ── catalogo: /api/v1/databases[/db/tables[/t]] ─────────────────

// con gli utenti (--users) si vede solo ciò su cui si ha qualche permesso; il resto è "not found"
static void handle_catalog(SvServer* s, const char* user, const char* rest, Response* rs) {
    char parts[3][128] = { "", "", "" };
    int np = 0;
    while (*rest == '/') rest++;
    while (*rest && np < 4) {
        const char* sl = strchr(rest, '/');
        size_t l = sl ? (size_t)(sl - rest) : strlen(rest);
        if (np == 3 || l >= sizeof(parts[0])) { json_error(rs, 404, "not found"); return; }
        memcpy(parts[np], rest, l);
        parts[np][l] = '\0';
        np++;
        rest += l;
        while (*rest == '/') rest++;
    }
    JsonBuf* b = &rs->body;
    rs->status = 200;
    mx_lock(&s->exec_mx);
    if (np == 0) {
        NameList* nl = db_list_databases();
        jb_lit(b, "{\"ok\":true,\"databases\":[");
        for (int i = 0, n = 0; nl && i < nl->count; i++) {
            if (!db_user_can_see(user, nl->names[i], NULL)) continue;
            if (n++) jb_lit(b, ",");
            jb_str(b, nl->names[i]);
        }
        jb_lit(b, "]}");
        db_namelist_free(nl);
    } else if (np == 2 && !strcmp(parts[1], "tables")) {
        bool vis = db_user_can_see(user, parts[0], NULL);
        NameList* tl = vis ? db_list_tables(parts[0]) : NULL;
        NameList* vl = vis ? db_list_views(parts[0]) : NULL;
        if (!tl) json_error(rs, 404, "database '%s' not found", parts[0]);
        else {
            jb_lit(b, "{\"ok\":true,\"database\":");
            jb_str(b, parts[0]);
            jb_lit(b, ",\"tables\":[");
            for (int i = 0, n = 0; i < tl->count; i++) {
                if (!db_user_can_see(user, parts[0], tl->names[i])) continue;
                if (n++) jb_lit(b, ",");
                jb_str(b, tl->names[i]);
            }
            jb_lit(b, "],\"views\":[");
            for (int i = 0, n = 0; vl && i < vl->count; i++) {
                if (!db_user_can_see(user, parts[0], vl->names[i])) continue;
                if (n++) jb_lit(b, ",");
                jb_str(b, vl->names[i]);
            }
            jb_lit(b, "]}");
        }
        db_namelist_free(tl);
        db_namelist_free(vl);
    } else if (np == 3 && !strcmp(parts[1], "tables")) {
        int nc = 0;
        ColumnInfo* cols = db_user_can_see(user, parts[0], parts[2]) ? db_list_columns(parts[0], parts[2], &nc) : NULL;
        if (!cols) json_error(rs, 404, "table '%s.%s' not found", parts[0], parts[2]);
        else {
            jb_lit(b, "{\"ok\":true,\"database\":");
            jb_str(b, parts[0]);
            jb_lit(b, ",\"table\":");
            jb_str(b, parts[2]);
            jb_lit(b, ",\"columns\":[");
            for (int i = 0; i < nc; i++) {
                if (i) jb_lit(b, ",");
                jb_lit(b, "{\"name\":");      jb_str(b, cols[i].name);
                jb_lit(b, ",\"type\":");      jb_str(b, cols[i].type);
                jb_printf(b, ",\"nullable\":%s,\"primary_key\":%s,\"auto_increment\":%s",
                          cols[i].nullable ? "true" : "false", cols[i].primary_key ? "true" : "false",
                          cols[i].auto_increment ? "true" : "false");
                jb_lit(b, ",\"default\":");
                if (cols[i].default_val[0]) jb_str(b, cols[i].default_val); else jb_lit(b, "null");
                jb_lit(b, "}");
            }
            jb_lit(b, "]");
            char* create = db_get_create_statement(parts[0], parts[2]);
            if (create) { jb_lit(b, ",\"create\":"); jb_str(b, create); db_free_string(create); }
            jb_lit(b, "}");
            db_columns_free(cols, nc);
        }
    } else json_error(rs, 404, "not found");
    mx_unlock(&s->exec_mx);
}

// ── file statici (una web app servita dallo stesso server: niente CORS) ──

static const char* mime_of(const char* path) {
    const char* dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    static const char* const map[][2] = {
        { ".html", "text/html; charset=utf-8" }, { ".htm", "text/html; charset=utf-8" },
        { ".js", "text/javascript; charset=utf-8" }, { ".mjs", "text/javascript; charset=utf-8" },
        { ".css", "text/css; charset=utf-8" }, { ".json", "application/json" }, { ".map", "application/json" },
        { ".webmanifest", "application/manifest+json" }, { ".xml", "application/xml" }, { ".rss", "application/rss+xml" },
        { ".atom", "application/atom+xml" }, { ".csv", "text/csv; charset=utf-8" }, { ".md", "text/markdown; charset=utf-8" },
        { ".txt", "text/plain; charset=utf-8" }, { ".sql", "text/plain; charset=utf-8" }, { ".ics", "text/calendar" },
        { ".svg", "image/svg+xml" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
        { ".gif", "image/gif" }, { ".ico", "image/x-icon" }, { ".webp", "image/webp" }, { ".avif", "image/avif" },
        { ".bmp", "image/bmp" }, { ".tif", "image/tiff" }, { ".tiff", "image/tiff" },
        { ".woff2", "font/woff2" }, { ".woff", "font/woff" }, { ".ttf", "font/ttf" }, { ".otf", "font/otf" },
        { ".mp4", "video/mp4" }, { ".m4v", "video/mp4" }, { ".webm", "video/webm" }, { ".ogv", "video/ogg" }, { ".mov", "video/quicktime" },
        { ".mp3", "audio/mpeg" }, { ".m4a", "audio/mp4" }, { ".ogg", "audio/ogg" }, { ".oga", "audio/ogg" }, { ".wav", "audio/wav" },
        { ".flac", "audio/flac" }, { ".opus", "audio/opus" }, { ".vtt", "text/vtt; charset=utf-8" },
        { ".pdf", "application/pdf" }, { ".zip", "application/zip" }, { ".gz", "application/gzip" }, { ".tar", "application/x-tar" },
        { ".7z", "application/x-7z-compressed" }, { ".wasm", "application/wasm" },
        { ".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" },
        { ".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
        { ".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcasecmp(dot, map[i][0])) return map[i][1];
    return "application/octet-stream";
}

static bool path_is(const char* path, int kind) {     // kind: S_IFREG o S_IFDIR
    struct stat st;
    return stat(path, &st) == 0 && (int)(st.st_mode & S_IFMT) == kind;
}

// dimensione e ora di modifica (anche file oltre 2 GB su Windows)
static bool file_info(const char* path, long long* size, long long* mtime) {
#ifdef _WIN32
    struct __stat64 st;
    if (_stat64(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return false;
#else
    struct stat st;
    if (stat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return false;
#endif
    *size = (long long)st.st_size;
    *mtime = (long long)st.st_mtime;
    return true;
}

// data HTTP (RFC 9110): "Sun, 06 Nov 1994 08:49:37 GMT", indipendente dalla lingua del sistema
static void http_date(long long t, char* out, size_t n) {
    static const char* const D[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* const M[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    time_t tt = (time_t)t;
    struct tm g;
#ifdef _WIN32
    gmtime_s(&g, &tt);
#else
    gmtime_r(&tt, &g);
#endif
    snprintf(out, n, "%s, %02d %s %04d %02d:%02d:%02d GMT", D[g.tm_wday % 7], g.tm_mday, M[g.tm_mon % 12],
             g.tm_year + 1900, g.tm_hour, g.tm_min, g.tm_sec);
}

// "bytes=a-b" | "bytes=a-" | "bytes=-n" (un solo intervallo). 1 = ok, 0 = da ignorare (file intero), -1 = 416
static int parse_range(const char* r, long long size, long long* from, long long* len) {
    if (strncmp(r, "bytes=", 6) || strchr(r, ',')) return 0;    // più intervalli: si manda tutto (consentito)
    const char* p = r + 6;
    char* e;
    if (*p == '-') {
        long long n = strtoll(p + 1, &e, 10);
        if (e == p + 1 || *e || n <= 0) return n == 0 && e != p + 1 && !*e ? -1 : 0;
        if (n > size) n = size;
        if (size == 0) return -1;
        *from = size - n; *len = n;
        return 1;
    }
    long long a = strtoll(p, &e, 10);
    if (e == p || *e != '-' || a < 0) return 0;
    const char* q = e + 1;
    long long b = size - 1;
    if (*q) { b = strtoll(q, &e, 10); if (e == q || *e || b < a) return 0; }
    if (a >= size) return -1;
    if (b >= size) b = size - 1;
    *from = a; *len = b - a + 1;
    return 1;
}

// una delle etichette di If-None-Match ("*", "x", W/"x", separate da virgole)
static bool etag_matches(const char* list, const char* etag) {
    if (!list[0]) return false;
    if (!strcmp(list, "*")) return true;
    const char* bare = etag + (etag[0] == 'W' ? 2 : 0);
    for (const char* p = list; (p = strstr(p, bare)); p += strlen(bare)) {
        char after = p[strlen(bare)];
        if (after == '\0' || after == ',' || after == ' ') return true;
    }
    return false;
}

static void set_own_headers(Response* rs, const char* text) {
    free(rs->own_headers);
    rs->own_headers = strdup(text);
    rs->extra_headers = rs->own_headers;
}

// 404 del sito: la pagina 404.html della cartella, se c'è
static void web_not_found(const Request* rq, Response* rs) {
    char p[4300];
    snprintf(p, sizeof(p), "%s/404.html", rq->root ? rq->root : ".");
    FILE* f = fopen(p, "rb" SV_FE);
    if (!f) { json_error(rs, 404, "not found"); return; }
    char chunk[65536];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 && rs->body.len < (1u << 20)) jb_raw(&rs->body, chunk, got);
    fclose(f);
    rs->status = 404;
    rs->content_type = "text/html; charset=utf-8";
}

// file statico: 304 se il browser l'ha già, 206 per un intervallo (video, download ripresi), altrimenti
// tutto; i testi piccoli vengono compressi da send_response, gli altri inviati a pezzi
static void serve_file(SvServer* s, const Request* rq, Response* rs, const char* full) {
    long long size, mtime;
    if (!file_info(full, &size, &mtime)) { web_not_found(rq, rs); return; }
    const char* ctype = mime_of(full);
    bool range = rq->range[0] && !strcmp(rq->method, "GET");
    bool gz = rq->accept_gzip && !range && compressible(ctype) && size >= GZIP_MIN && size <= (long long)GZIP_MAX;
    char etag[64], lm[40], hdr[400];
    snprintf(etag, sizeof(etag), "\"%llx-%llx%s\"", (unsigned long long)size, (unsigned long long)mtime, gz ? "-gz" : "");
    http_date(mtime, lm, sizeof(lm));
    int hl = snprintf(hdr, sizeof(hdr), "ETag: %s\r\nLast-Modified: %s\r\nCache-Control: no-cache\r\nAccept-Ranges: bytes\r\n", etag, lm);

    // già nella cache del browser (no-cache: chiede ogni volta, ma riceve il file solo se è cambiato)
    if (etag_matches(rq->if_none_match, etag) || (!rq->if_none_match[0] && rq->if_modified_since[0] && !strcmp(rq->if_modified_since, lm))) {
        rs->status = 304;
        rs->content_type = ctype;
        set_own_headers(rs, hdr);
        return;
    }
    long long from = 0, len = size;
    int r = range ? parse_range(rq->range, size, &from, &len) : 0;
    if (r < 0) {
        snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "Content-Range: bytes */%lld\r\n", size);
        set_own_headers(rs, hdr);
        rs->status = 416;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "range not satisfiable\n");
        return;
    }
    FILE* f = fopen(full, "rb" SV_FE);
    if (!f) { web_not_found(rq, rs); return; }
    if (r > 0) snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "Content-Range: bytes %lld-%lld/%lld\r\n", from, from + len - 1, size);
    set_own_headers(rs, hdr);
    rs->status = r > 0 ? 206 : 200;
    rs->content_type = ctype;
    if (gz) {                                              // in memoria: send_response lo comprime
        char chunk[65536];
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) jb_raw(&rs->body, chunk, got);
        fclose(f);
        if (rs->body.oom) json_error(rs, 500, "out of memory");
        return;
    }
    rs->file = f;
    rs->file_off = from;
    rs->file_len = len;
}

// ── PHP (FastCGI) ───────────────────────────────────────────────

#define MAX_CGI_PARAMS 160

// risposta CGI di PHP (intestazioni, riga vuota, corpo) -> Response
// fine delle intestazioni CGI: *hl = byte delle intestazioni, *skip = la riga vuota; false se non ancora arrivate
static bool cgi_head_end(const JsonBuf* out, size_t* hl, size_t* skip) {
    for (size_t i = 0; i < out->len; i++) {
        if (out->data[i] != '\n') continue;
        if (i + 1 < out->len && out->data[i + 1] == '\n') { *hl = i + 1; *skip = 1; return true; }
        if (i + 2 < out->len && out->data[i + 1] == '\r' && out->data[i + 2] == '\n') { *hl = i + 1; *skip = 2; return true; }
    }
    return false;
}

static void cgi_response(Response* rs, JsonBuf* out) {
    size_t hl = 0, skip = 0;
    cgi_head_end(out, &hl, &skip);
    if (!hl) {
        free(out->data);
        json_error(rs, 502, "PHP sent no headers");
        return;
    }
    JsonBuf hb = {0};
    int status = 0;
    bool location = false;
    rs->ctype[0] = '\0';
    char* p = out->data;
    char* end = out->data + hl;
    while (p < end) {
        char* e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        size_t l = (size_t)(e - p);
        if (l > 0 && p[l - 1] == '\r') l--;
        char* colon = memchr(p, ':', l);
        if (colon && colon > p) {
            size_t nl = (size_t)(colon - p);
            char* v = colon + 1;
            while (v < p + l && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)(p + l - v);
            #define IS(name) (nl == sizeof(name) - 1 && !strncasecmp(p, name, nl))
            if (IS("Status")) status = atoi(v);
            else if (IS("Content-Type")) snprintf(rs->ctype, sizeof(rs->ctype), "%.*s", (int)vl, v);
            else if (IS("Content-Length") || IS("Connection") || IS("Transfer-Encoding") || IS("Keep-Alive")) {}
            else {
                if (IS("Location")) location = true;
                jb_raw(&hb, p, nl);
                jb_lit(&hb, ": ");
                jb_raw(&hb, v, vl);
                jb_lit(&hb, "\r\n");
            }
            #undef IS
        }
        p = e + 1;
    }
    if (status < 100 || status > 999) status = location ? 302 : 200;
    size_t body_at = hl + skip;
    memmove(out->data, out->data + body_at, out->len - body_at);
    out->len -= body_at;
    free(rs->body.data);
    rs->body = *out;
    rs->status = status;
    rs->content_type = rs->ctype[0] ? rs->ctype : "text/html; charset=UTF-8";
    if (hb.oom) { free(hb.data); hb.data = NULL; }
    rs->own_headers = hb.data;                 // NUL-terminato da jb_raw
    rs->extra_headers = rs->own_headers;
}


// ── risposte di PHP in streaming ──
// Una risposta piccola resta in memoria (Content-Length, gzip). Quando supera PHP_STREAM_AT, o è un
// flusso di eventi (text/event-stream, "X-Accel-Buffering: no"), parte subito a pezzi (chunked):
// download ed export grandi senza tenerli in memoria, flush() e Server-Sent Events da PHP.
#define PHP_STREAM_AT (256 * 1024)

typedef struct {
    SvServer*      s;
    const Request* rq;
    Response*      rs;
    bool           started, failed;
} PhpStream;

static bool send_chunk(sock_t fd, bool chunked, const char* p, size_t n) {
    if (!n) return true;
    if (!chunked) return send_all(fd, p, n);
    char h[24];
    int hl = snprintf(h, sizeof(h), "%llx\r\n", (unsigned long long)n);
    return send_all(fd, h, (size_t)hl) && send_all(fd, p, n) && send_all(fd, "\r\n", 2);
}

static bool php_on_output(void* ctx, JsonBuf* out) {
    PhpStream* ps = ctx;
    if (ps->failed) return false;
    bool chunked = !ps->rq->http10;
    if (ps->started) {
        bool ok = send_chunk(ps->rq->fd, chunked, out->data, out->len);
        ps->rs->streamed_bytes += (long long)out->len;
        out->len = 0;
        if (!ok) ps->failed = true;
        return ok;
    }
    size_t hl, skip;
    if (!cgi_head_end(out, &hl, &skip)) return true;           // intestazioni non ancora complete
    char head[8192];
    size_t n = hl < sizeof(head) - 1 ? hl : sizeof(head) - 1;
    for (size_t i = 0; i < n; i++) head[i] = (char)tolower((unsigned char)out->data[i]);
    head[n] = '\0';
    bool events = strstr(head, "text/event-stream") || strstr(head, "x-accel-buffering: no");
    if (!events && out->len < PHP_STREAM_AT) return true;
    JsonBuf all = *out;                                         // cgi_response prende il buffer
    memset(out, 0, sizeof(*out));
    Response* rs = ps->rs;
    cgi_response(rs, &all);
    if (rs->status == 204 || rs->status == 304 || rs->status < 200) return true;   // niente corpo: via normale
    JsonBuf h = {0};
    jb_printf(&h, "HTTP/1.1 %d %s\r\nServer: SegVault/" SV_VERSION_STR "\r\nContent-Type: %s\r\n%s"
                  "X-Content-Type-Options: nosniff\r\n",
              rs->status, status_text(rs->status), rs->content_type,
              chunked ? "Transfer-Encoding: chunked\r\n" : "Connection: close\r\n");
    if (chunked) jb_printf(&h, "Connection: %s\r\n", ps->rq->keep_alive && !ps->s->stop ? "keep-alive" : "close");
    if (events) jb_lit(&h, "X-Accel-Buffering: no\r\n");
    if (rs->extra_headers) jb_raw(&h, rs->extra_headers, strlen(rs->extra_headers));
    jb_lit(&h, "\r\n");
    bool ok = !h.oom && send_all(ps->rq->fd, h.data, h.len) && send_chunk(ps->rq->fd, chunked, rs->body.data, rs->body.len);
    free(h.data);
    ps->started = true;
    rs->streamed = true;
    rs->streamed_bytes = (long long)rs->body.len;
    rs->body.len = 0;
    if (!ok) ps->failed = true;
    return ok;
}

static FcgiPool* php_acquire(SvServer* s, const char* want, char* used, size_t un, char* err, size_t errsz);
static FcgiPool* php_xd_swap(SvServer* s, FcgiPool* base, const char* ver);
static FcgiPool* php_cfg_swap(SvServer* s, FcgiPool* base, const char* extra, const char* ver, const char* where);
static bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn);
static const Site* find_site(SvServer* s, const char* name, size_t n);
static bool php_xdebug_trigger(const Request* rq);
static bool client_is_local(const Request* rq);
static void php_wanted(SvServer* s, const Request* rq, char* out, size_t n);
static void php_release(SvServer* s, FcgiPool* p);

// script: percorso nel sito ("/blog/index.php"); info: PATH_INFO ("" se manca)
// variabili CGI di una richiesta (le stesse per PHP via FastCGI e per i programmi CGI)
typedef struct {
    FcgiParam pr[MAX_CGI_PARAMS];
    int       n;
    char      filename[4096], translated[4096], port[16], rport[16], clen[24], server_name[256];
    char*     names;                      // testi delle intestazioni HTTP_* (liberare con free)
} CgiVars;

static void cgi_vars(SvServer* s, Request* rq, const char* script, const char* info, CgiVars* v) {
    char* filename = v->filename; char* translated = v->translated; char* port = v->port; char* rport = v->rport;
    char* clen = v->clen; char* server_name = v->server_name;
    translated[0] = '\0';
    snprintf(filename, sizeof(v->filename), "%s%s", rq->root_abs, script);
    if (info[0]) snprintf(translated, sizeof(v->translated), "%s%s", rq->root_abs, info);
    snprintf(port, sizeof(v->port), "%d", s->port);
    snprintf(rport, sizeof(v->rport), "%d", rq->client_port);
    snprintf(clen, sizeof(v->clen), "%llu", (unsigned long long)rq->body_len);   // non %zu: la printf di msvcrt non lo conosce
    snprintf(server_name, sizeof(v->server_name), "%s", rq->host[0] ? rq->host : s->cfg.bind_addr);
    char* colon = server_name[0] == '[' ? strchr(server_name, ']') : server_name;   // senza la porta
    if (colon && (colon = strchr(colon, ':'))) *colon = '\0';

    FcgiParam* pr = v->pr;
    int n = 0;
    #define P(k, v) do { if (n < MAX_CGI_PARAMS) { pr[n].name = (k); pr[n].value = (v); n++; } } while (0)
    P("GATEWAY_INTERFACE", "CGI/1.1");
    P("SERVER_SOFTWARE", "SegVault/" SV_VERSION_STR);
    P("SERVER_PROTOCOL", rq->http10 ? "HTTP/1.0" : "HTTP/1.1");
    P("SERVER_NAME", server_name);
    P("SERVER_ADDR", s->cfg.bind_addr);
    if (rq->https) snprintf(port, sizeof(v->port), "%d", rq->https_port);
    P("SERVER_PORT", port);
    P("REQUEST_SCHEME", rq->https ? "https" : "http");
    if (rq->https) P("HTTPS", "on");
    P("REQUEST_METHOD", rq->method);
    P("REQUEST_URI", rq->uri);
    P("QUERY_STRING", rq->query);
    P("DOCUMENT_ROOT", rq->root_abs);
    P("SCRIPT_NAME", script);
    P("SCRIPT_FILENAME", filename);
    if (info[0]) { P("PATH_INFO", info); P("PATH_TRANSLATED", translated); }
    P("REMOTE_ADDR", rq->client ? rq->client : "");
    P("REMOTE_PORT", rport);
    P("REDIRECT_STATUS", "200");                 // php-cgi con cgi.force_redirect lo richiede
    if (rq->has_length || rq->body_len) P("CONTENT_LENGTH", clen);
    if (rq->content_type[0]) P("CONTENT_TYPE", rq->content_type);

    // intestazioni della richiesta -> HTTP_NOME (in un solo blocco liberato alla fine)
    size_t hlen = rq->headers ? strlen(rq->headers) : 0;
    char* names = hlen ? malloc(hlen * 2 + 16) : NULL;
    size_t used = 0;
    for (char* line = names ? rq->headers : NULL; line && *line; ) {
        char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        char* c = memchr(line, ':', l);
        if (c && c > line) {
            size_t nl = (size_t)(c - line);
            // Content-Type / Length hanno già le loro variabili; Proxy aprirebbe la falla "httpoxy"
            bool skip = (nl == 12 && !strncasecmp(line, "Content-Type", 12)) || (nl == 14 && !strncasecmp(line, "Content-Length", 14)) ||
                        (nl == 5 && !strncasecmp(line, "Proxy", 5)) ||
                        (nl == 17 && !strncasecmp(line, "Transfer-Encoding", 17));   // il corpo arriva già decodificato
            if (!skip && used + nl + 6 + l + 2 < hlen * 2 + 16) {
                char* nm = names + used;
                memcpy(nm, "HTTP_", 5);
                for (size_t i = 0; i < nl; i++) {
                    char ch = line[i];
                    nm[5 + i] = ch == '-' ? '_' : (char)toupper((unsigned char)ch);
                }
                nm[5 + nl] = '\0';
                used += 5 + nl + 1;
                const char* hv = c + 1;
                while (*hv == ' ' || *hv == '\t') hv++;
                size_t vl = (size_t)(line + l - hv);
                while (vl > 0 && (hv[vl - 1] == ' ' || hv[vl - 1] == '\t')) vl--;
                char* vv = names + used;
                memcpy(vv, hv, vl);
                vv[vl] = '\0';
                used += vl + 1;
                bool dup = false;
                for (int i = 0; i < n; i++) if (!strcmp(pr[i].name, nm)) dup = true;   // primo valore vince
                if (!dup) P(nm, vv);
            }
        }
        line = e ? e + 2 : NULL;
    }
    #undef P
    v->n = n;
    v->names = names;
}

static void run_php(SvServer* s, Request* rq, Response* rs, const char* script, const char* info) {
    CgiVars* cv = malloc(sizeof(CgiVars));
    if (!cv) { json_error(rs, 500, "out of memory"); return; }
    cgi_vars(s, rq, script, info, cv);
    FcgiParam* pr = cv->pr;
    int n = cv->n;
    char* names = cv->names;

    JsonBuf out = {0}, errout = {0};
    char err[256];
    PhpStream ps = { s, rq, rs, false, false };
    bool head = !strcmp(rq->method, "HEAD");
    rs->svc = "php";
    char want[24], used[24];
    php_wanted(s, rq, want, sizeof(want));                // P4.7: versione del sito
    // P4.24: segvault.json del progetto: la sua versione (dopo --site-php, prima di .php-version) e le sue impostazioni
    char mver[24], mextra[2048], mwhere[4200];
    if (php_manifest(rq->root, mver, sizeof(mver), mextra, sizeof(mextra), mwhere, sizeof(mwhere)) && mver[0]) {
        const Site* mst = rq->site[0] ? find_site(s, rq->site, strlen(rq->site)) : NULL;
        if (!(mst && mst->php[0])) snprintf(want, sizeof(want), "%s", mver);
    }
    err[0] = '\0';
    FcgiPool* pool = php_acquire(s, want, used, sizeof(used), err, sizeof(err));
    if (pool && mextra[0]) pool = php_cfg_swap(s, pool, mextra, used, mwhere);
    // P4.8: la richiesta vuole il debugger. Solo da questo computer: con l'accesso dalla rete locale chiunque altro
    // potrebbe fermare l'IDE sui breakpoint o avere le pagine d'errore di xdebug.mode=develop (valori delle variabili)
    if (pool && client_is_local(rq) && php_xdebug_trigger(rq)) pool = php_xd_swap(s, pool, used);
    int r = pool ? fcgi_request(pool, pr, n, rq->body, rq->body_len, s->cfg.timeout_ms, 0, &out, &errout, err, sizeof(err),
                                head ? NULL : php_on_output, &ps)
                 : (err[0] ? 0 : snprintf(err, sizeof(err), "PHP was turned off"),
                    !strcmp(err, "PHP was turned off") ? 503 : 502);   // (502: la versione del sito non parte)
    if (pool) php_release(s, pool);
    free(names);
    free(cv);
    if (ps.started) {                         // risposta già partita: si chiude il flusso (o la connessione)
        free(out.data);
        if (r == 0 && !rq->http10) { if (!send_all(rq->fd, "0\r\n\r\n", 5)) rs->close = true; }
        else rs->close = true;
        if (r) fprintf(stderr, "[php] %s: %s (response cut)\n", script, err);
        if (errout.len && !errout.oom) {
            jb_raw(&errout, "", 1);
            if (!s->cfg.quiet) fprintf(stderr, "[php] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
            one_line(rs->detail, sizeof(rs->detail), errout.data);
        } else snprintf(rs->detail, sizeof(rs->detail), "php %s (streamed)", script);
        free(errout.data);
        return;
    }
    if (errout.len && !errout.oom) {
        jb_raw(&errout, "", 1);
        if (!s->cfg.quiet) fprintf(stderr, "[php] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
    }
    if (r) {
        free(out.data);
        json_error(rs, r, "PHP: %s", err);
        free(errout.data);
        return;
    }
    cgi_response(rs, &out);
    if (errout.len && !errout.oom) one_line(rs->detail, sizeof(rs->detail), errout.data);
    else snprintf(rs->detail, sizeof(rs->detail), "php %s", script);
    free(errout.data);
}


// programma CGI (Perl, Python, Ruby, .cgi): stesse variabili di PHP, una esecuzione per richiesta
static void run_cgi(SvServer* s, Request* rq, Response* rs, const char* script, const char* info) {
    rs->svc = "cgi";
    CgiVars* cv = malloc(sizeof(CgiVars));
    if (!cv) { json_error(rs, 500, "out of memory"); return; }
    cgi_vars(s, rq, script, info, cv);
    // "NOME=valore" per l'ambiente del processo
    JsonBuf eb = {0};
    size_t* offs = malloc(sizeof(size_t) * (size_t)(cv->n + 1));
    for (int i = 0; offs && i < cv->n; i++) {
        offs[i] = eb.len;
        jb_printf(&eb, "%s=%s", cv->pr[i].name, cv->pr[i].value ? cv->pr[i].value : "");
        jb_raw(&eb, "", 1);
    }
    const char** env = calloc((size_t)cv->n + 1, sizeof(char*));
    if (!offs || !env || eb.oom) {
        free(offs); free(env); free(eb.data); free(cv->names); free(cv);
        json_error(rs, 500, "out of memory");
        return;
    }
    for (int i = 0; i < cv->n; i++) env[i] = eb.data + offs[i];
    char path[4200];
    snprintf(path, sizeof(path), "%s%s", rq->root_abs, script);
    JsonBuf out = {0}, errout = {0};
    char err[300] = "";
    int r = cgi_exec(path, env, rq->body, rq->body_len, s->cfg.timeout_ms, (size_t)256 << 20, &out, &errout, err, sizeof(err));
    free(offs); free(env); free(eb.data); free(cv->names); free(cv);
    if (errout.len && !errout.oom) {
        jb_raw(&errout, "", 1);
        if (!s->cfg.quiet) fprintf(stderr, "[cgi] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
    }
    if (r) {
        free(out.data);
        json_error(rs, r, "CGI: %s", err);
        free(errout.data);
        return;
    }
    if (!out.len) { free(out.data); free(errout.data); json_error(rs, 502, "CGI: the program wrote nothing"); return; }
    cgi_response(rs, &out);
    if (errout.len && !errout.oom) one_line(rs->detail, sizeof(rs->detail), errout.data);
    else snprintf(rs->detail, sizeof(rs->detail), "cgi %s", script);
    free(errout.data);
}

// ── siti (virtual host) ─────────────────────────────────────────

// percorso assoluto con "/" come separatore (false se non esiste)
static bool abs_path(const char* in, char* out, size_t n) {
#ifdef _WIN32
    char tmp[4096];
    if (!_fullpath(tmp, in, sizeof(tmp))) return false;
    for (char* q = tmp; *q; q++) if (*q == '\\') *q = '/';
    if (!path_is(tmp, S_IFDIR)) return false;
#else
    char* tmp = realpath(in, NULL);
    if (!tmp) return false;
#endif
    size_t l = strlen(tmp);
    while (l > 1 && tmp[l - 1] == '/') tmp[--l] = '\0';
    bool ok = l < n;
    if (ok) memcpy(out, tmp, l + 1);
#ifndef _WIN32
    free(tmp);
#endif
    return ok;
}

// nome di una cartella usabile come sito: lettere, cifre, '-' e '_' (niente punti: niente "..")
static bool site_label(const char* s, size_t n) {
    if (n == 0 || n > 63) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_') return false;
    return true;
}

static bool has_index(const char* dir) {
    char p[4200];
    snprintf(p, sizeof(p), "%s/index.php", dir);
    if (path_is(p, S_IFREG)) return true;
    snprintf(p, sizeof(p), "%s/index.html", dir);
    return path_is(p, S_IFREG);
}

// radice di un sito automatico: la cartella, o la sua public/ se lei non ha un index (Laravel, Symfony)
static void auto_root(const char* dir, char* out, size_t n) {
    snprintf(out, n, "%.4000s", dir);
    if (has_index(dir)) return;
    char pub[4200];
    snprintf(pub, sizeof(pub), "%.4000s/public", dir);
    if (path_is(pub, S_IFDIR)) snprintf(out, n, "%.4000s", pub);
}

static const Site* find_site(SvServer* s, const char* name, size_t n) {
    for (int i = 0; i < s->n_sites; i++)
        if (strlen(s->sites[i].name) == n && !strncmp(s->sites[i].name, name, n)) return &s->sites[i];
    return NULL;
}

static bool use_site(SvServer* s, Request* rq, const char* name, size_t n) {
    const Site* st = find_site(s, name, n);
    char dir[4200];
    if (st && !st->dir) {
        rq->proxy = st;
    } else if (st) {
        snprintf(rq->root_buf, sizeof(rq->root_buf), "%s", st->dir);
    } else if (s->static_dir && !s->cfg.no_auto_sites && site_label(name, n)) {
        snprintf(dir, sizeof(dir), "%s/%.*s", s->static_dir, (int)n, name);
        if (!path_is(dir, S_IFDIR)) return false;
        auto_root(dir, rq->root_buf, sizeof(rq->root_buf));
    } else return false;
    snprintf(rq->site, sizeof(rq->site), "%.*s", (int)n, name);
    if (!rq->proxy) {
        rq->root = rq->root_buf;
        if (!abs_path(rq->root, rq->root_abs, sizeof(rq->root_abs))) snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", rq->root);
    }
    return true;
}

// sito della richiesta dall'Host: "blog.localhost" / "blog.test" / "api.blog.localhost" -> sito "blog",
// un nome completo configurato ("shop.example.com") -> quel sito; altrimenti la cartella del server
static void resolve_site(SvServer* s, Request* rq) {
    rq->root = s->static_dir;
    rq->proxy = NULL;
    rq->site[0] = '\0';
    rq->no_site[0] = '\0';
    if (s->doc_root) snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", s->doc_root);
    else if (!s->static_dir || !abs_path(s->static_dir, rq->root_abs, sizeof(rq->root_abs)))
        snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", s->static_dir ? s->static_dir : "");
    char h[256];
    snprintf(h, sizeof(h), "%s", rq->host);
    if (h[0] == '[') return;                                 // indirizzo IPv6
    char* colon = strchr(h, ':');
    if (colon) *colon = '\0';
    size_t l = strlen(h);
    while (l > 0 && h[l - 1] == '.') h[--l] = '\0';          // "blog.localhost."
    for (size_t i = 0; i < l; i++) h[i] = (char)tolower((unsigned char)h[i]);
    if (!l) return;
    if (!strcmp(h, SV_ADMIN_HOST)) { rq->admin_host = true; rq->root = NULL; return; }   // riservato: mai un sito né file
    if (find_site(s, h, l)) { use_site(s, rq, h, l); return; }
    static const char* const SUF[] = { ".localhost", ".test" };
    for (int k = 0; k < 2; k++) {
        size_t sl = strlen(SUF[k]);
        if (l <= sl || strcmp(h + l - sl, SUF[k])) continue;
        size_t bl = l - sl;
        if (use_site(s, rq, h, bl)) return;                  // "api.blog" (un sito con quel nome)
        const char* dot = NULL;                              // sottodominio: si guarda l'ultima etichetta
        for (size_t i = 0; i < bl; i++) if (h[i] == '.') dot = h + i;
        if (dot && use_site(s, rq, dot + 1, (size_t)(h + bl - dot - 1))) return;
        // nessun sito con quel nome: si servono i file della cartella predefinita come prima (un .htaccess che
        // reindirizza www.example.test, un percorso di un sito), ma dove sarebbe comparso il cruscotto (la pagina
        // principale senza index, o nessuna cartella web) una pagina 404 dice che il sito non c'è (no_site_here)
        const char* nm = dot ? dot + 1 : h;
        size_t nl = dot ? (size_t)(h + bl - dot - 1) : bl;
        if ((!s->static_dir || !s->cfg.no_auto_sites) && nl < sizeof(rq->no_site)) { memcpy(rq->no_site, nm, nl); rq->no_site[nl] = '\0'; }
        return;
    }
}

static bool client_is_local(const Request* rq) {
    return !rq->tunneled && rq->client && (!strncmp(rq->client, "127.", 4) || !strcmp(rq->client, "::1"));
}
static bool admin_request(const Request* rq);
static bool admin_moved(SvServer* s, const Request* rq, Response* rs, const char* path);
#ifdef _WIN32
int sv_win_private(const char* path, int is_dir);      // src/platform/win_acl.c
#endif

static void html_esc(JsonBuf* b, const char* t) {
    for (; *t; t++) {
        switch (*t) {
        case '<': jb_lit(b, "&lt;"); break;
        case '>': jb_lit(b, "&gt;"); break;
        case '&': jb_lit(b, "&amp;"); break;
        case '"': jb_lit(b, "&quot;"); break;
        case '\'': jb_lit(b, "&#39;"); break;
        default: jb_raw(b, t, 1);
        }
    }
}

// percorso in un URL (%xx per gli spazi e i caratteri speciali, "/" resta)
static void url_esc(JsonBuf* b, const char* t) {
    for (; *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (isalnum(c) || strchr("/-_.~", c)) jb_raw(b, t, 1);
        else jb_printf(b, "%%%02X", c);
    }
}

// CSS delle pagine del server (cruscotto, elenco dei file, errori del proxy): nello stile di Bootstrap 5 (stessi nomi
// di classe: card, badge, table-hover, btn), incorporato e piccolo. Niente CDN: le pagine funzionano offline e non
// fanno richieste fuori dal computer
static const char* const PAGE_CSS =
    ":root{--bg:#f5f6f8;--fg:#212529;--mut:#5c6670;--card:#fff;--line:#dee2e6;--head:#f8f9fa;--acc:#0d6efd;--acc-bg:#e7f1ff;"
    "--ok:#198754;--ok-bg:#d1e7dd;--off:#6c757d;--off-bg:#e9ecef;--bad:#dc3545;--bad-bg:#f8d7da;--code:#f1f3f5;--shadow:0 1px 2px rgba(0,0,0,.05)}"
    "@media(prefers-color-scheme:dark){:root{--bg:#121417;--fg:#dee2e6;--mut:#9aa4ae;--card:#1b1f24;--line:#2f353c;--head:#22272e;--acc:#6ea8fe;"
    "--acc-bg:#1d2a3d;--ok:#75b798;--ok-bg:#13291f;--off:#adb5bd;--off-bg:#2b3035;--bad:#ea868f;--bad-bg:#2c1416;--code:#22272e;--shadow:none}}"
    "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,-apple-system,'Segoe UI',Roboto,"
    "'Helvetica Neue',Arial,sans-serif;-webkit-font-smoothing:antialiased}a{color:var(--acc);text-decoration:none}a:hover{text-decoration:underline}"
    "main,.container{max-width:1240px;margin:0 auto;padding:0 20px}main{padding-top:24px;padding-bottom:40px}"
    "h1{font-size:1.6rem;font-weight:600;margin:0 0 4px}h2{font-size:1.05rem;font-weight:600;margin:32px 0 12px;display:flex;align-items:center;gap:8px}main>h2:first-child{margin-top:0}"
    ".sub{color:var(--mut);margin:0 0 20px}p{margin:0 0 12px}"
    "code,.mono{font:13.5px/1.45 ui-monospace,SFMono-Regular,Menlo,Consolas,'Liberation Mono',monospace}"
    "code{background:var(--code);border-radius:4px;padding:1px 5px;overflow-wrap:anywhere}"
    ".topbar{background:var(--card);border-bottom:1px solid var(--line)}.topbar .container{display:flex;align-items:center;gap:12px;height:56px}"
    ".brand{font-weight:700;font-size:1.15rem;color:var(--fg)}.topbar nav{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}"
    ".btn{display:inline-block;font-size:.875rem;line-height:1.5;padding:4px 12px;border-radius:6px;border:1px solid var(--line);color:var(--fg);"
    "background:var(--card);white-space:nowrap}.btn:hover{background:var(--head);text-decoration:none}"
    ".btn-primary{background:var(--acc);border-color:var(--acc);color:#fff}.btn-primary:hover{background:var(--acc);filter:brightness(1.1)}"
    ".badge{display:inline-block;font-size:.75rem;font-weight:600;line-height:1;padding:.35em .65em;border-radius:50rem;white-space:nowrap;"
    "background:var(--off-bg);color:var(--off)}.badge.on{background:var(--ok-bg);color:var(--ok)}.badge.bad{background:var(--bad-bg);color:var(--bad)}"
    ".badge.acc{background:var(--acc-bg);color:var(--acc)}.badge.count{font-weight:500}"
    ".cards{display:grid;grid-template-columns:repeat(auto-fill,minmax(330px,1fr));grid-auto-flow:dense;gap:16px}.card code,.card .mono,.card a.mono{white-space:nowrap}"
    ".card{background:var(--card);border:1px solid var(--line);border-radius:8px;box-shadow:var(--shadow);display:flex;flex-direction:column;min-width:0}"
    ".card-head{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:10px 16px;border-bottom:1px solid var(--line);"
    "background:var(--head);border-radius:8px 8px 0 0;font-weight:600}.card-body{padding:14px 16px;display:flex;flex-direction:column;gap:6px;flex:1}"
    ".card-body .main{font-size:1rem;overflow-wrap:anywhere}.hint{color:var(--mut);font-size:.85rem;overflow-wrap:anywhere}"
    ".card-body .btn{align-self:flex-start;margin-top:auto}"
    ".wrap{overflow-x:auto;background:var(--card);border:1px solid var(--line);border-radius:8px;box-shadow:var(--shadow)}"
    "table{width:100%;border-collapse:separate;border-spacing:0}th,td{text-align:left;padding:10px 16px;border-bottom:1px solid var(--line);vertical-align:middle}"
    "th{font-size:.8rem;font-weight:600;color:var(--mut);text-transform:uppercase;letter-spacing:.04em;background:var(--head)}"
    "tr:last-child td{border-bottom:0}tbody tr:hover td{background:var(--head)}td.n,th.n{text-align:right;white-space:nowrap}td.n{color:var(--mut)}"
    ".site{font-weight:600}.links{display:flex;gap:10px;flex-wrap:wrap;font-size:.85rem}"
    ".path{max-width:420px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;direction:rtl;text-align:left;color:var(--mut)}"
    ".cmd{margin:2px 0 4px;padding:8px 10px;background:var(--code);border-radius:6px;white-space:pre-wrap;overflow-wrap:normal;"
    "font:13px/1.5 ui-monospace,SFMono-Regular,Menlo,Consolas,'Liberation Mono',monospace;color:var(--fg)}"
    "@media(max-width:400px){.cards{grid-template-columns:1fr}.card code{white-space:normal}}"
    ".empty{background:var(--card);border:1px dashed var(--line);border-radius:8px;padding:20px;color:var(--mut)}"
    "footer{color:var(--mut);font-size:.85rem;margin-top:32px}"
    "@media(max-width:640px){.path{max-width:180px}th:nth-child(4),td:nth-child(4){display:none}}";

static void page_start(JsonBuf* b, const char* title) {
    jb_lit(b, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<meta name=\"color-scheme\" content=\"light dark\"><title>");
    html_esc(b, title);
    jb_lit(b, "</title><style>");
    jb_raw(b, PAGE_CSS, strlen(PAGE_CSS));
    jb_lit(b, "</style></head><body><main>");
}

// che cosa c'è in una cartella di progetto (per il cruscotto)
static const char* project_kind(const char* dir) {
    static const struct { const char* file; const char* kind; } K[] = {
        { "artisan", "Laravel" }, { "wp-load.php", "WordPress" }, { "wp-config.php", "WordPress" }, { "bin/console", "Symfony" },
        { "craft", "Craft CMS" }, { "spark", "CodeIgniter" }, { "core/lib/Drupal.php", "Drupal" }, { "web/core/lib/Drupal.php", "Drupal" },
        { "configuration.php", "Joomla" }, { "composer.json", "PHP" }, { "index.php", "PHP" }, { "public/index.php", "PHP" },
        { "package.json", "Node" }, { "index.html", "Static" },
    };
    char p[4300];
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, K[i].file);
        if (path_is(p, S_IFREG)) return K[i].kind;
    }
    return "Folder";
}

typedef struct { char name[256]; bool dir; long long size, mtime; } DirEnt;

static int dirent_cmp(const void* a, const void* b) {
    const DirEnt* x = a; const DirEnt* y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

// voci di una cartella senza i file nascosti, cartelle prima (NULL se non si apre)
static DirEnt* list_dir(const char* dir, int* count) {
    *count = 0;
    DIR* d = opendir(dir);
    if (!d) return NULL;
    int cap = 64, n = 0;
    DirEnt* v = malloc(sizeof(DirEnt) * (size_t)cap);
    struct dirent* e;
    while (v && (e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(v[0].name)) continue;
        if (n == cap) {
            if (cap >= 100000) break;
            DirEnt* nv = realloc(v, sizeof(DirEnt) * (size_t)cap * 2);
            if (!nv) break;
            v = nv; cap *= 2;
        }
        char p[4400];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        DirEnt* de = &v[n];
        snprintf(de->name, sizeof(de->name), "%s", e->d_name);
        de->dir = path_is(p, S_IFDIR);
        de->size = de->mtime = 0;
        if (!de->dir && !file_info(p, &de->size, &de->mtime)) continue;
        n++;
    }
    closedir(d);
    if (v) qsort(v, (size_t)n, sizeof(DirEnt), dirent_cmp);
    *count = n;
    return v;
}

static void human_size(long long n, char* out, size_t sz) {
    if (n < 1024) snprintf(out, sz, "%lld B", n);
    else if (n < 1024 * 1024) snprintf(out, sz, "%.1f KB", n / 1024.0);
    else if (n < 1024LL * 1024 * 1024) snprintf(out, sz, "%.1f MB", n / 1048576.0);
    else snprintf(out, sz, "%.1f GB", n / 1073741824.0);
}

// elenco dei file di una cartella senza index (--dir-listing)
static void dir_listing(const Request* rq, Response* rs, const char* full) {
    int n;
    DirEnt* v = list_dir(full, &n);
    if (!v) { web_not_found(rq, rs); return; }
    JsonBuf* b = &rs->body;
    char title[2200];
    snprintf(title, sizeof(title), "Index of %s", rq->path);
    page_start(b, title);
    jb_lit(b, "<h1>Index of ");
    html_esc(b, rq->path);
    jb_lit(b, "</h1><p class=\"sub\">");
    html_esc(b, rq->site[0] ? rq->site : "localhost");
    jb_lit(b, "</p><div class=\"wrap\"><table><tr><th>Name</th><th class=\"n\">Size</th><th class=\"n\">Modified</th></tr>");
    if (strcmp(rq->path, "/")) jb_lit(b, "<tr><td><a href=\"../\">../</a></td><td></td><td></td></tr>");
    for (int i = 0; i < n; i++) {
        jb_lit(b, "<tr><td><a href=\"");
        url_esc(b, v[i].name);
        if (v[i].dir) jb_lit(b, "/");
        jb_lit(b, "\">");
        html_esc(b, v[i].name);
        if (v[i].dir) jb_lit(b, "/");
        jb_lit(b, "</a></td><td class=\"n\">");
        if (!v[i].dir) {
            char hs[32], when[32];
            human_size(v[i].size, hs, sizeof(hs));
            time_t t = (time_t)v[i].mtime;
            struct tm tmv;
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tmv);
            jb_printf(b, "%s</td><td class=\"n\">%s", hs, when);
        } else jb_lit(b, "</td><td class=\"n\">");
        jb_lit(b, "</td></tr>");
    }
    jb_lit(b, "</table></div></main></body></html>");
    free(v);
    rs->status = 200;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
}

static void php_site_version(SvServer* s, const char* name, const char* root, char* out, size_t n);
static bool php_installed(SvServer* s, const char* ver);
// riga di un sito nel cruscotto: indirizzo (anche HTTPS), tipo di progetto, versione di PHP (P4.7), cartella
static void dash_site_row(SvServer* s, JsonBuf* b, const char* name, const char* kind, const char* where, bool link,
                          const char* php, bool php_ok, const char* php_def) {
    jb_lit(b, "<tr><td>");
    if (link) {
        jb_lit(b, "<a class=\"site\" href=\"http://");
        html_esc(b, name);
        jb_printf(b, ".localhost:%d/\">", s->port);
        html_esc(b, name);
        jb_lit(b, ".localhost</a>");
        jb_printf(b, "<div class=\"links\"><span class=\"hint\">:%d</span>", s->port);
        if (s->https_fd != BAD_SOCK) {
            jb_lit(b, "<a href=\"https://");
            html_esc(b, name);
            jb_printf(b, ".localhost:%d/\">https</a>", s->https_port);
        }
        jb_lit(b, "</div>");
    } else { jb_lit(b, "<span class=\"site\">"); html_esc(b, name); jb_lit(b, "</span>"); }
    bool plain = !strcmp(kind, "Static") || !strcmp(kind, "Proxy") || !strcmp(kind, "Node");
    jb_printf(b, "</td><td><span class=\"badge%s\">", plain ? "" : " acc");
    html_esc(b, kind);
    jb_lit(b, "</span></td><td>");
    if (php && php[0]) {
        jb_printf(b, "<span class=\"badge%s\" title=\"%s\">", php_ok ? " on" : " bad",
                  php_ok ? "from the site setting or its .php-version file" : "not installed: the default PHP answers");
        html_esc(b, php);
        if (php_ok) jb_lit(b, "</span>"); else jb_lit(b, " missing</span>");
    } else if (php_def) {
        jb_lit(b, "<span class=\"hint\">default");
        if (php_def[0]) { jb_lit(b, " ("); html_esc(b, php_def); jb_lit(b, ")"); }
        jb_lit(b, "</span>");
    } else jb_lit(b, "<span class=\"hint\">&mdash;</span>");
    jb_lit(b, "</td><td><div class=\"path mono\" title=\"");
    html_esc(b, where);
    jb_lit(b, "\">&lrm;");
    html_esc(b, where);
    jb_lit(b, "&lrm;</div></td></tr>");
}

// scheda di un servizio: titolo, stato, valore principale (HTML già pronto), suggerimento, pulsante facoltativo
static void dash_card_cls(JsonBuf* b, const char* cls, const char* title, bool on, const char* main_html, const char* hint_html,
                          const char* btn_href, const char* btn_text) {
    jb_printf(b, "<div class=\"card%s%s\"><div class=\"card-head\"><span>", cls ? " " : "", cls ? cls : "");
    html_esc(b, title);
    jb_printf(b, "</span><span class=\"badge%s\">%s</span></div><div class=\"card-body\"><div class=\"main\">%s</div>",
              on ? " on" : "", on ? "running" : "off", main_html);
    if (hint_html && hint_html[0]) jb_printf(b, "<div class=\"hint\">%s</div>", hint_html);
    if (btn_href) jb_printf(b, "<a class=\"btn\" href=\"%s\">%s</a>", btn_href, btn_text);
    jb_lit(b, "</div></div>");
}
static void dash_card(JsonBuf* b, const char* title, bool on, const char* main_html, const char* hint_html,
                      const char* btn_href, const char* btn_text) {
    dash_card_cls(b, NULL, title, on, main_html, hint_html, btn_href, btn_text);
}

// versione della predefinita chiesta a php-cgi stesso ("PHP 8.5.13 (cgi-fcgi) ..."), quando il percorso non la dice
// (/usr/bin/php-cgi, php/php-cgi.exe). Una volta, per il cruscotto; senza shell né input di altri (il percorso è della
// configurazione), errori scartati
static void php_probe_version(SvServer* s) {
#ifndef _WIN32
    mx_lock(&s->svc_mx);
    bool need = !s->php_ver[0] && s->php_cgi_path && !s->php_fcgi_addr && !s->php_probed;
    s->php_probed = true;
    char path[1024];
    snprintf(path, sizeof(path), "%s", s->php_cgi_path ? s->php_cgi_path : "");
    mx_unlock(&s->svc_mx);
    if (!need || strchr(path, '\'')) return;
    char cmd[1200], line[256] = "";
    snprintf(cmd, sizeof(cmd), "'%s' -n -v 2>/dev/null", path);
    FILE* f = popen(cmd, "r");
    if (!f) return;
    if (!fgets(line, sizeof(line), f)) line[0] = '\0';
    pclose(f);
    char v[24];
    if (strncmp(line, "PHP ", 4) || !fcgi_version_match(line + 4, line + 4)) return;
    size_t k = 0;
    while (k + 1 < sizeof(v) && (isdigit((unsigned char)line[4 + k]) || line[4 + k] == '.')) { v[k] = line[4 + k]; k++; }
    v[k] = '\0';
    mx_lock(&s->svc_mx);
    if (!s->php_ver[0]) snprintf(s->php_ver, sizeof(s->php_ver), "%s", v);
    mx_unlock(&s->svc_mx);
#else
    (void)s;
#endif
}

static void dashboard(SvServer* s, Response* rs) {
    JsonBuf* b = &rs->body;
    php_probe_version(s);
    // stato dei servizi (i socket in ascolto dicono se un servizio è acceso: il contesto TLS esiste anche per MySQL)
    bool web_https = s->https_fd != BAD_SOCK, mysql_on = s->mysql_fd != BAD_SOCK, mail_on = s->mail_fd != BAD_SOCK && s->mail;
    char php_desc[400] = "", php_ver[24] = "", vers_html[1200] = "";
    bool php_on;
    mx_lock(&s->svc_mx);                                  // (i pool di PHP cambiano con sv_server_service)
    php_on = s->php != NULL;
    if (php_on) snprintf(php_desc, sizeof(php_desc), "%s", fcgi_pool_describe(s->php));
    snprintf(php_ver, sizeof(php_ver), "%s", s->php_ver);
    size_t vl = 0;
    for (int i = 0; i < s->npv && vl + 120 < sizeof(vers_html); i++)
        vl += (size_t)snprintf(vers_html + vl, sizeof(vers_html) - vl, "%s<span class=\"badge%s\" title=\"%s\">%s%s</span>",
                               i ? " " : "", s->pv[i].pool ? " on" : s->pv[i].failed ? " bad" : "",
                               s->pv[i].pool ? "running" : s->pv[i].failed ? "failed to start" : "starts with the first request",
                               s->pv[i].ver, s->pv[i].failed ? " failed" : "");
    mx_unlock(&s->svc_mx);

    jb_lit(b, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<meta name=\"color-scheme\" content=\"light dark\"><title>SegVault</title><style>");
    jb_raw(b, PAGE_CSS, strlen(PAGE_CSS));
    jb_lit(b, "</style></head><body><header class=\"topbar\"><div class=\"container\"><span class=\"brand\">SegVault</span>"
              "<span class=\"badge\">" SV_VERSION_STR "</span><nav>");
    if (mail_on) jb_lit(b, "<a class=\"btn\" href=\"/.segvault/mail/\">Mail</a>");
    jb_lit(b, "<a class=\"btn\" href=\"/.segvault/\">Sites</a></nav></div></header><main>");

    // servizi
    jb_lit(b, "<h2>Services</h2><div class=\"cards\">");
    char m[1600], h[1600];
    snprintf(m, sizeof(m), "<a class=\"mono\" href=\"http://localhost:%d/\">http://localhost:%d</a>", s->port, s->port);
    JsonBuf hb = {0};
    if (s->static_dir && !s->cfg.no_auto_sites)
        jb_printf(&hb, "Every folder of the web folder is a site at <code>NAME.localhost:%d</code>", s->port);
    else jb_lit(&hb, "Static files and PHP of the web folder");
    if (s->static_dir) {                                  // (percorso lungo: la fine, intero al passaggio del mouse)
        jb_lit(&hb, "<div class=\"path mono\" title=\"");
        html_esc(&hb, s->static_dir);
        jb_lit(&hb, "\">&lrm;");
        html_esc(&hb, s->static_dir);
        jb_lit(&hb, "&lrm;</div>");
    }
    jb_raw(&hb, "", 1);
    dash_card(b, "Web", true, m, hb.data ? hb.data : "", NULL, NULL);
    free(hb.data);

    if (php_on) {
        JsonBuf pm = {0};
        if (php_ver[0]) { jb_lit(&pm, "PHP "); html_esc(&pm, php_ver); }
        else jb_lit(&pm, "PHP");
        jb_lit(&pm, " <span class=\"hint\">default</span>");
        if (vers_html[0]) { jb_lit(&pm, "<div class=\"links\" style=\"margin-top:6px\">"); jb_raw(&pm, vers_html, strlen(vers_html)); jb_lit(&pm, "</div>"); }
        jb_raw(&pm, "", 1);
        JsonBuf ph = {0};
        html_esc(&ph, php_desc);
        if (vers_html[0]) jb_lit(&ph, ". A site picks its version in a <code>.php-version</code> file");
        jb_raw(&ph, "", 1);
        dash_card(b, "PHP", true, pm.data ? pm.data : "PHP", ph.data ? ph.data : "", NULL, NULL);
        free(pm.data); free(ph.data);
    } else dash_card(b, "PHP", false, "Off", s->php_cgi_path || s->php_fcgi_addr ? "Turn it on from the app" : "Start with <code>--php auto</code>", NULL, NULL);

    if (mysql_on) {
        snprintf(m, sizeof(m), "<span class=\"mono\">127.0.0.1:%d</span>", s->mysql_port);
        snprintf(h, sizeof(h), "<pre class=\"cmd\">mysql -h 127.0.0.1 -P %d -u root -p</pre>", s->mysql_port);
        dash_card(b, "MySQL protocol", true, m, h, NULL, NULL);
    } else dash_card(b, "MySQL protocol", false, "Off", "Start with <code>--mysql-port 3306</code>", NULL, NULL);

    if (web_https) {
        snprintf(m, sizeof(m), "<a class=\"mono\" href=\"https://localhost:%d/\">https://localhost:%d</a>", s->https_port, s->https_port);
        JsonBuf th = {0};
        if (h2_enabled()) jb_lit(&th, "HTTP/2 &middot; ");
        html_esc(&th, tls_library(s->tls));
        jb_lit(&th, "<div class=\"path mono\" title=\"");
        html_esc(&th, tls_ca_path(s->tls));
        jb_lit(&th, "\">&lrm;CA ");
        html_esc(&th, tls_ca_path(s->tls));
        jb_lit(&th, "&lrm;</div>");
        jb_raw(&th, "", 1);
        dash_card(b, "HTTPS", true, m, th.data ? th.data : "", NULL, NULL);
        free(th.data);
    } else dash_card(b, "HTTPS", false, "Off", "Start with <code>--https-port 8443</code>", NULL, NULL);

    if (mail_on) {
        int n = mail_count(s->mail);
        snprintf(m, sizeof(m), "%d message%s caught", n, n == 1 ? "" : "s");
        snprintf(h, sizeof(h), "SMTP <span class=\"mono\">127.0.0.1:%d</span>; PHP <code>mail()</code> lands here", s->mail_port);
        dash_card(b, "Mail catcher", true, m, h, "/.segvault/mail/", "Open inbox");
    } else dash_card(b, "Mail catcher", false, "Off", "Start with <code>--mail-port 1025</code>", NULL, NULL);

    // l'API HTTP è per i programmi (script, app, frontend JavaScript), non una pagina: niente link (dal browser
    // risponderebbe col JSON dell'errore di autenticazione), un esempio da copiare
    if (s->api[0]) {
        JsonBuf am = {0}, ah = {0};
        jb_lit(&am, "SQL over HTTP, for programs <span class=\"hint\">(not a page)</span>");
        jb_raw(&am, "", 1);
        bool auth = s->token || s->root_pw || s->cfg.require_login;
        jb_printf(&ah, "<pre class=\"cmd\">curl http://127.0.0.1:%d", s->port);
        html_esc(&ah, s->api);
        jb_printf(&ah, "/query -H 'Content-Type: application/json' %s-d '{\"sql\":\"SELECT 1\"}'</pre>",
                  auth ? "-H 'Authorization: Bearer TOKEN' " : "");
        if (s->cfg.require_login) jb_lit(&ah, "With users: <code>-u user:password</code> instead of the token");
        else if (s->token) jb_lit(&ah, "TOKEN: the token the server was started with");
        else if (s->root_pw) jb_lit(&ah, "TOKEN: the root password (file <code>root-password</code> of the data folder); "
                                         "not needed by programs of your own OS user");
        jb_lit(&ah, "<br>Reference: <code>docs/API.md</code>");   // (nella cartella del progetto)
        jb_raw(&ah, "", 1);
        dash_card_cls(b, NULL, "HTTP API", true, am.data ? am.data : "", ah.data ? ah.data : "", NULL, NULL);
        free(am.data); free(ah.data);
    }
    jb_lit(b, "</div>");

    // siti
    int shown = 0;
    JsonBuf rows = {0};
    char pv[24];
    for (int i = 0; i < s->n_sites; i++) {
        const Site* st = &s->sites[i];
        char where[600];
        if (st->dir) snprintf(where, sizeof(where), "%s", st->dir);
        else snprintf(where, sizeof(where), "proxy \xe2\x86\x92 http://%s:%d", st->phost, st->pport);
        bool full = strchr(st->name, '.') != NULL;
        if (st->dir) php_site_version(s, st->name, st->dir, pv, sizeof(pv));
        dash_site_row(s, &rows, st->name, st->dir ? project_kind(st->dir) : "Proxy", where, !full,
                      st->dir ? pv : NULL, st->dir && php_installed(s, pv), st->dir && php_on ? php_ver : NULL);
        shown++;
    }
    if (s->static_dir && !s->cfg.no_auto_sites) {
        int n;
        DirEnt* v = list_dir(s->static_dir, &n);
        for (int i = 0; v && i < n; i++) {
            if (!v[i].dir || !site_label(v[i].name, strlen(v[i].name)) || find_site(s, v[i].name, strlen(v[i].name))) continue;
            char dir[4400], root[4400];
            snprintf(dir, sizeof(dir), "%s/%s", s->static_dir, v[i].name);
            auto_root(dir, root, sizeof(root));
            php_site_version(s, NULL, root, pv, sizeof(pv));
            dash_site_row(s, &rows, v[i].name, project_kind(dir), root, true, pv, php_installed(s, pv), php_on ? php_ver : NULL);
            shown++;
        }
        free(v);
    }
    jb_printf(b, "<h2>Sites <span class=\"badge count\">%d</span></h2>", shown);
    if (shown) {
        jb_lit(b, "<div class=\"wrap\"><table class=\"table-hover\"><thead><tr><th>Site</th><th>Type</th><th>PHP</th><th>Root</th></tr></thead><tbody>");
        if (rows.data) jb_raw(b, rows.data, rows.len);
        jb_lit(b, "</tbody></table></div>");
    } else {
        jb_lit(b, "<div class=\"empty\">No sites yet. Every folder in the web folder");
        if (s->static_dir) { jb_lit(b, " (<code>"); html_esc(b, s->static_dir); jb_lit(b, "</code>)"); }
        jb_lit(b, " becomes <code>http://NAME.localhost</code>; a dev server becomes a site with <code>--site NAME=http://127.0.0.1:5173</code>.</div>");
    }
    free(rows.data);
    jb_lit(b, "<footer>SegVault " SV_VERSION_STR " &middot; this page is visible only from this computer</footer></main></body></html>");
    rs->status = 200;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
}

// Windows apre lo stesso file con nomi diversi: "a.php." e "a.php " (punti e spazi finali tolti),
// "HTACCE~1" (nome corto 8.3 di .htaccess), caratteri jolly. Un segmento così non è mai valido: altrimenti
// /wp-config.php. non sarebbe PHP per il router ma aprirebbe wp-config.php, e /ENV~1 aprirebbe .env
static bool win_alias_segment(const char* p) {
#ifdef _WIN32
    const bool win = true;
#else
    const bool win = false;
#endif
    for (const char* q = p; *q; ) {
        while (*q == '/') q++;
        const char* e = q;
        while (*e && *e != '/') e++;
        if (e > q) {
            char last = e[-1];
            if (win && (last == '.' || last == ' ')) return true;
            for (const char* c = q; c < e; c++) {
                if (win && (*c == '<' || *c == '>' || *c == '|' || *c == '"' || *c == '*' || *c == '?')) return true;
                if (win && *c == '~' && c + 1 < e && c[1] >= '0' && c[1] <= '9') return true;
            }
        }
        q = e;
    }
    return false;
}

// file che non si mostrano mai come testo (sorgenti eseguibili da PHP o inclusi, segreti)
static bool never_serve(const char* p) {
    const char* slash = strrchr(p, '/');
    const char* name = slash ? slash + 1 : p;
    const char* dot = strrchr(name, '.');
    if (!dot) return false;
    static const char* const EXT[] = { ".phtml", ".phar", ".php3", ".php4", ".php5", ".php7", ".php8", ".phps", ".inc" };
    for (size_t i = 0; i < sizeof(EXT) / sizeof(EXT[0]); i++) if (!strcasecmp(dot, EXT[i])) return true;
    return false;
}

// file del formato SegVault (dati, catalogo, utenti con gli hash delle password, log): mai serviti, anche se un
// BACKUP TO li ha messi dentro la cartella di un sito (CR-B6)
static bool segvault_data_file(const char* path) {
    const char* b = strrchr(path, '/');
    b = b ? b + 1 : path;
    static const char* const F[] = { "segvault.db", "segvault.cat", "segvault.free", "segvault.wal", "users.dat", "sequences.txt" };
    for (size_t i = 0; i < sizeof(F) / sizeof(F[0]); i++) {
        size_t l = strlen(F[i]);
        // anche "users.dat." / "users.dat::$DATA" e simili alias di Windows
        if (!strncasecmp(b, F[i], l) && (b[l] == '\0' || b[l] == '.' || b[l] == ':' || b[l] == ' ')) return true;
    }
    return false;
}

// sito web (static_dir): file statici, script .php, cartelle con index.php / index.html,
// e il "front controller" (un percorso che non esiste va a /index.php: URL di WordPress e Laravel)
static bool no_site_here(const Request* rq) {
    return rq->no_site[0] && !rq->proxy && !strcmp(rq->path, "/") && (!rq->root || !has_index(rq->root));
}
static void no_site_page(SvServer* s, Request* rq, Response* rs) {
    JsonBuf* b = &rs->body;
    page_start(b, "No such site");
    jb_lit(b, "<h1>No site called &ldquo;");
    html_esc(b, rq->no_site);
    jb_lit(b, "&rdquo;</h1>");
    if (client_is_local(rq)) {                            // (i percorsi del computer solo a chi è su questo computer)
        if (s->static_dir && !s->cfg.no_auto_sites) {
            jb_lit(b, "<p class=\"sub\">Every folder of the web folder is a site. Create the folder <code>");
            html_esc(b, s->static_dir);
            jb_lit(b, "/");
            html_esc(b, rq->no_site);
            jb_lit(b, "</code> and reload this page.</p>");
        } else if (!s->static_dir)
            jb_lit(b, "<p class=\"sub\">This server has no web folder yet: choose one in the app (Server &rsaquo; Web folder) or start "
                      "<code>segvault-server</code> with <code>--static DIR</code>. Every folder inside it becomes a site.</p>");
        else jb_lit(b, "<p class=\"sub\">Sites from folders are turned off (<code>--no-auto-sites</code>); add it with <code>--site NAME=DIR</code>.</p>");
        jb_printf(b, "<p><a class=\"btn\" href=\"http://localhost:%d/\">All sites</a></p>", s->port);
    } else jb_lit(b, "<p class=\"sub\">This server has no site with that name.</p>");
    jb_lit(b, "</main></body></html>");
    rs->status = 404;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
    snprintf(rs->detail, sizeof(rs->detail), "no site %.100s", rq->no_site);
}

static void proj_procs(SvServer* s, const char* root);
static void handle_web(SvServer* s, Request* rq, Response* rs) {
    proj_procs(s, rq->root);                              // P4.10: i processi del progetto, alla prima richiesta
    if (no_site_here(rq)) { no_site_page(s, rq, rs); return; }
    const char* p = rq->path;
    // niente "..", backslash o percorsi nascosti: si resta dentro static_dir
    for (const char* q = p; *q; q++) {
        if (*q == '\\' || *q == ':') { web_not_found(rq, rs); return; }
        // file nascosti e ".." no; /.well-known/ sì (certificati ACME, security.txt, ...)
        if (*q == '/' && q[1] == '.' && !(q == p && !strncmp(q, "/.well-known/", 13))) { web_not_found(rq, rs); return; }
    }
    if (win_alias_segment(p)) { web_not_found(rq, rs); return; }
    if (segvault_data_file(p)) { web_not_found(rq, rs); return; }
    // .htaccess del sito (mod_rewrite, Require all denied, Options -Indexes), come Apache
    if (!rq->rw_done && !s->cfg.no_htaccess) {
        rq->rw_done = true;
        RwRequest rr = { rq->root, rq->path, rq->query, rq->method, rq->host, rq->headers, rq->client, NULL,
                         rq->https ? rq->https_port : s->port, rq->https };
        char the_request[8300];
        snprintf(the_request, sizeof(the_request), "%s %s HTTP/1.%d", rq->method, rq->uri, rq->http10 ? 0 : 1);
        rr.the_request = the_request;
        RwResult* rw = malloc(sizeof(RwResult));
        if (!rw) { json_error(rs, 500, "out of memory"); return; }
        rw_apply(&rr, rw);
        if (rw->error[0] && !s->cfg.quiet) fprintf(stderr, "[htaccess] %s\n", rw->error);
        rq->no_listing = rw->no_listing;
        if (rw->action == RW_TOO_LONG || (rw->action == RW_REWRITE && (strlen(rw->path) >= sizeof(rq->path) ||
                                                                       strlen(rw->query) >= sizeof(rq->query)))) {
            free(rw);                                  // una regola produrrebbe un indirizzo troppo lungo: 414, non troncato
            json_error(rs, 414, "request target too long after the .htaccess rewrite");
            return;
        }
        if (rw->action == RW_FORBIDDEN || rw->action == RW_GONE) {
            int st = rw->action == RW_FORBIDDEN ? 403 : 410;
            free(rw);
            json_error(rs, st, st == 403 ? "forbidden (.htaccess)" : "gone");
            return;
        }
        if (rw->action == RW_REDIRECT) {
            size_t ll = strlen(rw->location);
            bool bad = false;
            for (size_t i = 0; i < ll; i++) if (rw->location[i] == '\r' || rw->location[i] == '\n') bad = true;
            if (!bad) {
                rs->own_headers = malloc(ll + 32);
                if (rs->own_headers) {
                    sprintf(rs->own_headers, "Location: %s\r\n", rw->location);
                    rs->extra_headers = rs->own_headers;
                }
            }
            rs->status = rw->status;
            rs->content_type = "text/plain; charset=utf-8";
            jb_lit(&rs->body, "redirect\n");
            snprintf(rs->detail, sizeof(rs->detail), "htaccess -> %.100s", rw->location);
            free(rw);
            return;
        }
        if (rw->action == RW_REWRITE) {               // si ricomincia con il nuovo percorso (controlli compresi)
            if (rw->path[0] != '/') { free(rw); web_not_found(rq, rs); return; }
            snprintf(rq->path, sizeof(rq->path), "%s", rw->path);
            snprintf(rq->query, sizeof(rq->query), "%s", rw->query);
            free(rw);
            handle_web(s, rq, rs);
            return;
        }
        free(rw);
    }
    bool get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    char script[2048] = "", info[2048] = "", full[4096];

    // /a/b.php o /a/b.php/resto (PATH_INFO)
    for (const char* q = p; (q = ci_strstr(q, ".php")); q += 4)
        if (q[4] == '\0' || q[4] == '/') {
            snprintf(script, sizeof(script), "%.*s", (int)(q + 4 - p), p);
            snprintf(info, sizeof(info), "%s", q + 4);
            break;
        }
    // programmi CGI (--cgi): /cgi-bin/a.pl, /x.py/resto (PATH_INFO); solo file che esistono
    bool cgi = false;
    if (!script[0] && s->cfg.cgi) {
        size_t pl = strlen(p);
        for (size_t i = 1; i <= pl && !cgi; i++) {
            if (i < pl && p[i] != '/') continue;
            if (!cgi_is_script(p, i)) continue;
            int n = snprintf(full, sizeof(full), "%s%.*s", rq->root, (int)i, p);
            if (n < 0 || (size_t)n >= sizeof(full) || !path_is(full, S_IFREG)) continue;
            snprintf(script, sizeof(script), "%.*s", (int)i, p);
            snprintf(info, sizeof(info), "%s", p + i);
            cgi = true;
        }
    }
    if (!script[0]) {
        int n = snprintf(full, sizeof(full), "%s%s", rq->root, p);
        if (n < 0 || (size_t)n >= sizeof(full) - 16) { web_not_found(rq, rs); return; }
        if (path_is(full, S_IFDIR)) {
            size_t pl = strlen(p);
            if (pl == 0 || p[pl - 1] != '/') {             // /cartella -> /cartella/ (i link relativi funzionano)
                const char* qm = strchr(rq->uri, '?');
                size_t ul = qm ? (size_t)(qm - rq->uri) : strlen(rq->uri);
                rs->own_headers = malloc(ul + strlen(rq->uri) + 32);
                if (!rs->own_headers) { json_error(rs, 500, "out of memory"); return; }
                sprintf(rs->own_headers, "Location: %.*s/%s\r\n", (int)ul, rq->uri, qm ? qm : "");
                rs->extra_headers = rs->own_headers;
                rs->status = 301;
                rs->content_type = "text/plain; charset=utf-8";
                jb_lit(&rs->body, "moved\n");
                return;
            }
            char idx[4096 + 16];
            snprintf(idx, sizeof(idx), "%sindex.php", full);
            if (path_is(idx, S_IFREG)) snprintf(script, sizeof(script), "%sindex.php", p);
            else {
                snprintf(idx, sizeof(idx), "%sindex.html", full);
                if (!path_is(idx, S_IFREG)) {
                    if (!get) { web_not_found(rq, rs); return; }
                    if (!strcmp(p, "/") && admin_moved(s, rq, rs, "/.segvault/")) {}   // il cruscotto sta altrove
                    else if (s->cfg.dir_listing && !rq->no_listing) dir_listing(rq, rs, full);
                    else web_not_found(rq, rs);
                    return;
                }
                strcat(full, "index.html");
            }
        } else if (!path_is(full, S_IFREG)) {
            char idx[4096];
            snprintf(idx, sizeof(idx), "%s/index.php", rq->root);
            if (s->php && path_is(idx, S_IFREG)) snprintf(script, sizeof(script), "/index.php");
            else { web_not_found(rq, rs); return; }
        }
    }
    if (cgi) { run_cgi(s, rq, rs, script, info); return; }
    // senza --cgi il sorgente di un programma CGI non si mostra (come per PHP): .cgi e .pl ovunque, .py e .rb in /cgi-bin/
    if (!s->cfg.cgi) {
        size_t pl = strlen(p);
        bool in_bin = !strncmp(p, "/cgi-bin/", 9);
        if (pl > 4 && (!strcasecmp(p + pl - 4, ".cgi") || !strcasecmp(p + pl - 3, ".pl") ||
                       (in_bin && (!strcasecmp(p + pl - 3, ".py") || !strcasecmp(p + pl - 3, ".rb"))))) {
            json_error(rs, 403, "CGI programs are not enabled on this server (start it with --cgi)");
            return;
        }
    }
    if (script[0]) {
        if (!s->php) {                    // il codice sorgente (con le password del database) non si mostra mai
            json_error(rs, 403, "PHP is not enabled on this server (start it with --php)");
            return;
        }
        snprintf(full, sizeof(full), "%s%s", rq->root, script);
        if (!path_is(full, S_IFREG)) { web_not_found(rq, rs); return; }
        run_php(s, rq, rs, script, info);
        return;
    }
    if (!get) {
        rs->extra_headers = "Allow: GET, HEAD\r\n";
        json_error(rs, 405, "use GET");
        return;
    }
    if (never_serve(full)) { json_error(rs, 403, "this file type is never served as text"); return; }
    serve_file(s, rq, rs, full);
}

// ── instradamento ───────────────────────────────────────────────

// "localhost", "127.x.x.x" o "[::1]", con o senza porta
static bool is_loopback_host(const char* h) {
    char name[256];
    snprintf(name, sizeof(name), "%s", h);
    char* colon = name[0] == '[' ? strchr(name, ']') : strrchr(name, ':');
    if (colon && name[0] == '[') colon[1] = '\0';
    else if (colon) *colon = '\0';
    size_t nl = strlen(name);
    if (nl > 10 && !strcasecmp(name + nl - 10, ".localhost")) return true;    // RFC 6761: sempre questa macchina
    return !strcasecmp(name, "localhost") || !strncmp(name, "127.", 4) || !strcmp(name, "[::1]");
}

// pagine di amministrazione del computer (cruscotto, posta catturata con il suo inoltro): solo da questo computer e
// solo sull'host SV_ADMIN_HOST (un'origine tutta loro). Prima rispondevano su ogni host locale che non fosse un sito,
// quindi anche su http://localhost:PORTA/, dove sta il sito predefinito (la cartella web, come htdocs di XAMPP): il
// suo JavaScript, o un plugin, le leggeva con una fetch della stessa origine (email catturate, link di reset compresi).
// Un dominio che punta a 127.0.0.1 (DNS rebinding) non ha questo Host. In più ci vuole il cookie di sessione (admin_ok)
static bool admin_request(const Request* rq) {
    return client_is_local(rq) && rq->admin_host;
}

// HMAC-SHA256 (RFC 2104) del testo msg con la chiave dell'installazione
static void admin_hmac(const uint8_t key[32], const char* msg, char hex[65]) {
    size_t ml = strlen(msg);
    uint8_t* b = malloc(64 + (ml > 32 ? ml : 32));
    uint8_t ih[32], mac[32];
    memset(mac, 0, sizeof(mac));
    if (b) {
        for (int i = 0; i < 64; i++) b[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36);
        memcpy(b + 64, msg, ml);
        auth_sha256(b, 64 + ml, ih);
        for (int i = 0; i < 64; i++) b[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x5c);
        memcpy(b + 64, ih, 32);
        auth_sha256(b, 96, mac);
        free(b);
    }
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { hex[2 * i] = hx[mac[i] >> 4]; hex[2 * i + 1] = hx[mac[i] & 15]; }
    hex[64] = '\0';
}
// cookie di sessione: "1.SCADENZA.CASUALE.HMAC" (30 giorni). Niente stato nel server: vale finché la chiave non cambia
static bool admin_cookie_make(SvServer* s, char* out, size_t n) {
    char nonce[40], msg[96], mac[65];
    if (!sv_random_token(nonce, 16)) return false;
    snprintf(msg, sizeof(msg), "1.%lld.%s", (long long)time(NULL) + 30LL * 86400, nonce);
    admin_hmac(s->admin_key, msg, mac);
    snprintf(out, n, "%s.%s", msg, mac);
    return true;
}
static bool admin_ok(SvServer* s, const Request* rq) {
    const char* c = rq->admin_cookie;
    const char* dot = strrchr(c, '.');
    if (strncmp(c, "1.", 2) || !dot || strlen(dot + 1) != 64 || (size_t)(dot - c) >= 96) return false;
    char msg[96], mac[65];
    memcpy(msg, c, (size_t)(dot - c));
    msg[dot - c] = '\0';
    if (atoll(msg + 2) < (long long)time(NULL)) return false;
    admin_hmac(s->admin_key, msg, mac);
    return secret_equal(mac, dot + 1);
}
// codice monouso di un link (admin_login): valido una volta, per 10 minuti
static bool admin_code_take(SvServer* s, const char* code) {
    if (strlen(code) != 32) return false;
    bool ok = false;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; i < 4; i++)
        if (s->admin_code[i][0] && s->admin_code_exp[i] > now && secret_equal(s->admin_code[i], code)) { s->admin_code[i][0] = '\0'; ok = true; }
    mx_unlock(&s->conn_mx);
    return ok;
}
bool sv_server_admin_link(SvServer* s, const char* next, char* out, size_t n) {
    char code[40];
    if (!s || !out || !sv_random_token(code, 16)) return false;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    int k = 0;
    for (int i = 1; i < 4; i++) if (s->admin_code_exp[i] < s->admin_code_exp[k]) k = i;   // il più vecchio o scaduto
    snprintf(s->admin_code[k], sizeof(s->admin_code[k]), "%s", code);
    s->admin_code_exp[k] = now + 10 * 60 * 1000;
    mx_unlock(&s->conn_mx);
    bool nx = next && !strncmp(next, "/.segvault/", 11) && !strpbrk(next, "\r\n\\&#") && !strstr(next, "//");
    snprintf(out, n, "http://%s:%d/.segvault/login?code=%s%s%s", SV_ADMIN_HOST, s->port, code, nx ? "&next=" : "", nx ? next : "");
    return true;
}
// chiave dell'installazione: dal file (64 cifre esadecimali), altrimenti nuova (e salvata, solo il proprietario)
static bool admin_key_load(SvServer* s) {
    const char* path = s->cfg.admin_key_file;
    char hx[80] = "";
    bool have = false;
    if (path) {
        FILE* f = fopen(path, "rb" SV_FE);
        if (f) { size_t l = fread(hx, 1, 64, f); fclose(f); hx[l < 64 ? l : 64] = '\0'; have = l == 64 && strspn(hx, "0123456789abcdef") == 64; }
    }
    if (!have) {
        if (!sv_random_token(hx, 32)) return false;
        if (path) {
            remove(path);                                     // (un file rovinato si rifà: le sessioni vecchie scadono)
#ifdef _WIN32
            FILE* f = fopen(path, "wb");
#else
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            FILE* f = fd >= 0 ? fdopen(fd, "wb") : NULL;
            if (!f && fd >= 0) close(fd);
#endif
            if (f) {
                bool ok = fprintf(f, "%s\n", hx) > 0;
                ok = fclose(f) == 0 && ok;
#ifdef _WIN32
                if (ok) sv_win_private(path, 0);
#endif
                if (!ok) remove(path);
            }
        }
    }
    for (int i = 0; i < 32; i++) {
        char b[3] = { hx[2 * i], hx[2 * i + 1], 0 };
        s->admin_key[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    memset(hx, 0, sizeof(hx));
    return true;
}

// Difesa dai siti aperti nel browser dell'utente:
// - un'altra pagina può inviare un POST text/plain senza preflight CORS: con un Origin non
//   ammesso la richiesta viene rifiutata prima di eseguire qualsiasi cosa;
// - DNS rebinding (un dominio che punta a 127.0.0.1): senza token l'Host deve essere locale.
static const char* origin_problem(SvServer* s, const Request* rq) {
    if (!s->token && rq->host[0] && !is_loopback_host(rq->host) && !strncmp(s->cfg.bind_addr, "127.", 4))
        return "Host not allowed (the server only answers to localhost)";
    if (!rq->origin[0]) return NULL;                       // non da un browser (curl, app, backend)
    if (s->cors && (!strcmp(s->cors, "*") || !strcmp(s->cors, rq->origin))) return NULL;
    // stessa origine: la pagina è servita da questo server (--static). Non per gli host dei siti (blog.localhost,
    // *.test, siti configurati): le loro pagine contengono codice di terzi (plugin, pacchetti npm, XSS) che non deve
    // poter usare l'API di amministrazione (CR-A2)
    if (rq->site[0]) return "Origin not allowed: the SegVault API does not answer to the pages of a site (use --cors to allow one)";
    const char* o = rq->origin;
    if (!strncmp(o, "http://", 7) && rq->host[0] && !strcasecmp(o + 7, rq->host)) return NULL;
    if (!strncmp(o, "https://", 8) && rq->host[0] && !strcasecmp(o + 8, rq->host)) return NULL;
    return "Origin not allowed (start the server with --cors to allow this web app)";
}

// ── login con utente e password (Authorization: Basic) ─────────

static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    unsigned acc = 0;
    int bits = 0;
    for (; *in && *in != '='; in++) {
        int v = b64v(*in);
        if (v < 0) { if (*in == ' ') continue; return 0; }
        acc = (acc << 6 | (unsigned)v) & 0xFFFFu;        // bastano gli ultimi 16 bit
        bits += 6;
        if (bits >= 8) { bits -= 8; if (n + 1 >= cap) return 0; out[n++] = (char)((acc >> bits) & 0xFF); }
    }
    out[n] = '\0';
    return n;
}

// le credenziali giuste si ricordano per un minuto (l'hash della password è volutamente lento);
// chiave = SHA-256 di "utente:password", mai la password. Una password cambiata smette di valere
// entro un minuto, un utente eliminato subito (la query controlla che esista)
#define LOGIN_CACHE 16
#define LOGIN_TTL_MS (60 * 1000)
// ver: versione degli utenti quando il login è entrato in cache; una modifica qualsiasi (ALTER USER, DROP USER,
// GRANT...) invalida tutte le voci, così una password cambiata non vale più nemmeno per un minuto
static struct { uint8_t key[32]; char user[64]; double until; unsigned long ver; } g_login_cache[LOGIN_CACHE];

// ── tentativi di login sbagliati (P2.6) ─────────────────────────
// Per coppia utente + indirizzo: i primi LOGIN_FREE_FAILS errori non costano niente (errori di battitura), poi
// ogni errore raddoppia l'attesa prima del prossimo tentativo (1 s, 2 s, 4 s, ... fino a 5 minuti). Durante
// l'attesa i tentativi si rifiutano senza calcolare l'hash; un login riuscito azzera il conto.
// Anche per indirizzo da solo (P3.11), con più errori gratis: con 64 voci e solo la coppia utente + indirizzo,
// chi provava password per "root" alternandole con 64 nomi inventati faceva uscire la voce di root dalla
// tabella e il conto ripartiva da zero a ogni giro, senza mai aspettare.
#define LOGIN_FREE_FAILS 5
#define LOGIN_FREE_FAILS_ADDR 20
#define LOGIN_MAX_WAIT_MS (5 * 60 * 1000)

static uint64_t login_key(const char* user, const char* addr) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = user ? user : ""; *p; p++) h = (h ^ (uint8_t)tolower((unsigned char)*p)) * 1099511628211ull;
    h = (h ^ 0xff) * 1099511628211ull;
    for (const char* p = addr ? addr : ""; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h | 1;
}

#define LOGIN_FORGET_MS (15 * 60 * 1000)      // un conto fermo da 15 minuti si dimentica

// chiave del solo indirizzo (un utente che nessuno può chiamare così: '\x01'). Non per la macchina stessa:
// lì girano tutte le app di sviluppo, e una con la password sbagliata in un ciclo bloccherebbe le altre
static bool login_loopback(const char* a) {
    return a && (!strncmp(a, "127.", 4) || !strcmp(a, "::1") || !strncmp(a, "::ffff:127.", 11));
}
static uint64_t login_addr_key(const char* addr) { return login_loopback(addr) ? 0 : login_key("\x01", addr); }

static double login_wait_of(SvServer* s, uint64_t k, double now) {
    for (int i = 0; i < LOGIN_SLOTS; i++)
        if (s->login_fail[i].key == k) return s->login_fail[i].until > now ? s->login_fail[i].until - now : 0;
    return 0;
}

// millisecondi da aspettare prima di poter riprovare (0 = si può): la coppia utente + indirizzo o l'indirizzo
static double login_blocked(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    uint64_t ka = login_addr_key(addr);
    double a = login_wait_of(s, login_key(user, addr), now), b = ka ? login_wait_of(s, ka, now) : 0;
    mx_unlock(&s->conn_mx);
    return a > b ? a : b;
}

// conta un errore sulla voce k (creata se manca): free errori gratis, poi l'attesa raddoppia
static void login_count(SvServer* s, uint64_t k, int free_fails, double now) {
    int slot = -1;
    for (int i = 0; i < LOGIN_SLOTS && slot < 0; i++) if (s->login_fail[i].key == k) slot = i;
    if (slot >= 0 && now - s->login_fail[slot].last > LOGIN_FORGET_MS) s->login_fail[slot].fails = 0;
    if (slot < 0) {
        // una voce libera, altrimenti quella meno recente fra le non bloccate: una voce che sta facendo
        // aspettare qualcuno esce solo se lo fanno tutte (servono LOGIN_SLOTS coppie bloccate insieme)
        int best = -1;
        for (int i = 0; i < LOGIN_SLOTS; i++) {
            if (!s->login_fail[i].key) { best = i; break; }
            bool blocking = s->login_fail[i].until > now;
            if (best < 0) { best = i; continue; }
            bool best_blocking = s->login_fail[best].until > now;
            if ((best_blocking && !blocking) || (best_blocking == blocking && s->login_fail[i].last < s->login_fail[best].last)) best = i;
        }
        slot = best;
        memset(&s->login_fail[slot], 0, sizeof(s->login_fail[slot]));
        s->login_fail[slot].key = k;
    }
    int f = ++s->login_fail[slot].fails;
    s->login_fail[slot].last = now;
    if (f >= free_fails) {
        int sh = f - free_fails;
        double wait = sh >= 20 ? LOGIN_MAX_WAIT_MS : 1000.0 * (double)(1u << sh);
        s->login_fail[slot].until = now + (wait > LOGIN_MAX_WAIT_MS ? LOGIN_MAX_WAIT_MS : wait);
    }
}

static void login_failed(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    login_count(s, login_key(user, addr), LOGIN_FREE_FAILS, now);
    uint64_t ka = login_addr_key(addr);
    if (ka) login_count(s, ka, LOGIN_FREE_FAILS_ADDR, now);
    mx_unlock(&s->conn_mx);
}

// azzera solo la coppia: il conto dell'indirizzo resta (un account valido non cancella i tentativi sugli altri)
static void login_succeeded(SvServer* s, const char* user, const char* addr) {
    uint64_t k = login_key(user, addr);
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_SLOTS; i++) if (s->login_fail[i].key == k) memset(&s->login_fail[i], 0, sizeof(s->login_fail[i]));
    mx_unlock(&s->conn_mx);
}

static bool basic_login(SvServer* s, const char* b64, const char* client, char* user, size_t un, double* wait) {
    char dec[400];
    if (!b64_decode(b64, dec, sizeof(dec))) return false;
    char* colon = strchr(dec, ':');
    if (!colon) return false;
    *colon = '\0';
    uint8_t key[32];
    *colon = ':';
    auth_sha256(dec, strlen(dec), key);
    *colon = '\0';
    unsigned long uver = db_users_version();
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_CACHE; i++)
        if (g_login_cache[i].until > now && g_login_cache[i].ver == uver && !memcmp(g_login_cache[i].key, key, 32) &&
            !strcmp(g_login_cache[i].user, dec)) {
            snprintf(user, un, "%s", dec);
            mx_unlock(&s->conn_mx);
            return true;
        }
    mx_unlock(&s->conn_mx);
    *wait = login_blocked(s, dec, client);
    if (*wait > 0) { memset(colon + 1, 0, strlen(colon + 1)); return false; }   // troppi errori: non si prova nemmeno
    bool ok = db_login(dec, colon + 1);
    memset(colon + 1, 0, strlen(colon + 1));
    if (!ok) {
        login_failed(s, dec, client);
        sleep_ms(300);                           // rallenta i tentativi di indovinare la password
        return false;
    }
    login_succeeded(s, dec, client);
    snprintf(user, un, "%s", dec);
    mx_lock(&s->conn_mx);
    int slot = 0;
    for (int i = 1; i < LOGIN_CACHE; i++) if (g_login_cache[i].until < g_login_cache[slot].until) slot = i;
    memcpy(g_login_cache[slot].key, key, 32);
    snprintf(g_login_cache[slot].user, sizeof(g_login_cache[slot].user), "%s", dec);
    g_login_cache[slot].until = now + LOGIN_TTL_MS;
    g_login_cache[slot].ver = uver;
    mx_unlock(&s->conn_mx);
    return true;
}

// GET /api/v1/metrics: contatori del server e del motore nel formato di testo di Prometheus (0.0.4)
static void metrics_text(SvServer* s, JsonBuf* b) {
    unsigned long long req[SVC_N][6], lat[SVC_N][LAT_N + 1];
    double lsum[SVC_N];
    mx_lock(&s->conn_mx);
    memcpy(req, s->m_req, sizeof(req));
    memcpy(lat, s->m_lat, sizeof(lat));
    memcpy(lsum, s->m_lat_sum, sizeof(lsum));
    mx_unlock(&s->conn_mx);
    SvStats st;
    sv_server_stats(s, &st);
    DbEngineStats es;
    bool eng = db_engine_stats(&es);
    static const char* const CLS[6] = { "1xx", "2xx", "3xx", "4xx", "5xx", "other" };
    jb_lit(b, "# HELP segvault_info SegVault version.\n# TYPE segvault_info gauge\n");
    jb_printf(b, "segvault_info{version=\"%s\"} 1\n", SV_VERSION_STR);
    jb_lit(b, "# HELP segvault_uptime_seconds Seconds since the server started.\n# TYPE segvault_uptime_seconds gauge\n");
    jb_printf(b, "segvault_uptime_seconds %.0f\n", st.uptime_s);
    jb_lit(b, "# HELP segvault_connections Open client connections.\n# TYPE segvault_connections gauge\n");
    jb_printf(b, "segvault_connections %d\n", st.connections);
    jb_lit(b, "# HELP segvault_requests_total Requests served, by service and status class.\n# TYPE segvault_requests_total counter\n");
    for (int i = 0; i < SVC_N; i++)
        for (int k = 0; k < 6; k++)
            if (req[i][k]) jb_printf(b, "segvault_requests_total{service=\"%s\",code=\"%s\"} %llu\n", SVC_NAME[i], CLS[k], req[i][k]);
    jb_lit(b, "# HELP segvault_request_duration_seconds Time to serve a request, by service.\n"
              "# TYPE segvault_request_duration_seconds histogram\n");
    for (int i = 0; i < SVC_N; i++) {
        unsigned long long cum = 0, tot = 0;
        for (int k = 0; k <= LAT_N; k++) tot += lat[i][k];
        if (!tot) continue;
        for (int k = 0; k < LAT_N; k++) {
            cum += lat[i][k];
            jb_printf(b, "segvault_request_duration_seconds_bucket{service=\"%s\",le=\"%g\"} %llu\n", SVC_NAME[i], LAT_LE[k] / 1000.0, cum);
        }
        jb_printf(b, "segvault_request_duration_seconds_bucket{service=\"%s\",le=\"+Inf\"} %llu\n", SVC_NAME[i], tot);
        jb_printf(b, "segvault_request_duration_seconds_sum{service=\"%s\"} %.6f\n", SVC_NAME[i], lsum[i] / 1000.0);
        jb_printf(b, "segvault_request_duration_seconds_count{service=\"%s\"} %llu\n", SVC_NAME[i], tot);
    }
    jb_lit(b, "# HELP segvault_rows_sent_total Rows returned by queries.\n# TYPE segvault_rows_sent_total counter\n");
    jb_printf(b, "segvault_rows_sent_total %lld\n", st.rows_sent);
    if (!eng) return;
    #define MG(name, help, type, fmt, v) jb_printf(b, "# HELP segvault_" name " " help "\n# TYPE segvault_" name " " type "\nsegvault_" name " " fmt "\n", v)
    MG("buffer_pool_frames", "Pages the buffer pool can hold.", "gauge", "%d", es.pool_frames);
    MG("buffer_pool_used_frames", "Pages in the buffer pool now.", "gauge", "%d", es.pool_used);
    MG("buffer_pool_requests_total", "Page requests to the buffer pool.", "counter", "%llu", es.pool_requests);
    MG("buffer_pool_hits_total", "Page requests served from memory.", "counter", "%llu", es.pool_hits);
    MG("buffer_pool_misses_total", "Page requests read from disk.", "counter", "%llu", es.pool_misses);
    MG("buffer_pool_evictions_total", "Pages evicted from the buffer pool.", "counter", "%llu", es.pool_evictions);
    MG("pages_written_total", "Dirty pages written to the data file.", "counter", "%llu", es.pages_written);
    MG("data_file_bytes", "Size of the data file.", "gauge", "%lld", es.db_pages * (long long)es.page_size);
    MG("wal_bytes", "Size of the transaction log.", "gauge", "%lld", es.wal_bytes);
    MG("wal_records_total", "Records written to the transaction log.", "counter", "%llu", es.wal_records);
    MG("checkpoints_total", "Checkpoints of the transaction log.", "counter", "%llu", es.checkpoints);
    MG("lock_waits_total", "Lock requests that had to wait.", "counter", "%llu", es.lock_waits);
    MG("deadlocks_total", "Deadlocks found (one transaction was refused).", "counter", "%llu", es.deadlocks);
    MG("open_transactions", "Transactions open in all sessions.", "gauge", "%d", es.open_transactions);
    MG("databases", "Databases.", "gauge", "%d", es.databases);
    MG("tables", "Tables in all databases.", "gauge", "%d", es.tables);
    #undef MG
}

// percorsi dell'API di SegVault (dopo il prefisso)
static bool api_route(const char* sub) {
    static const char* const R[] = { "/health", "/status", "/metrics", "/query", "/endpoints", "/sessions", "/databases", "/admin-link" };
    for (size_t i = 0; i < sizeof(R) / sizeof(R[0]); i++) {
        size_t l = strlen(R[i]);
        if (!strncmp(sub, R[i], l) && (sub[l] == '\0' || sub[l] == '/')) return true;
    }
    return false;
}

// GET /.segvault/mail/api/events (P4.14): flusso Server-Sent Events, un evento a ogni messaggio salvato o cancellato
// (la pagina della posta si aggiorna subito invece di chiedere ogni 1,5 s). Tiene il thread della connessione (o un
// worker HTTP/2): al massimo MAIL_SSE_MAX flussi insieme, oltre 503 e la pagina torna a chiedere da sé
#define MAIL_SSE_MAX 8
static atomic_int g_mail_sse;
static void mail_events(SvServer* s, Request* rq, Response* rs) {
    if (atomic_fetch_add(&g_mail_sse, 1) >= MAIL_SSE_MAX) {
        atomic_fetch_sub(&g_mail_sse, 1);
        json_error(rs, 503, "too many mail event streams");
        return;
    }
    static const char H[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                            "X-Accel-Buffering: no\r\nConnection: close\r\n\r\nretry: 2000\n\n";
    rs->status = 200;
    rs->close = true;
    rs->streamed = true;
    snprintf(rs->detail, sizeof(rs->detail), "mail events");
    bool ok = send_all(rq->fd, H, sizeof(H) - 1);
    long last = mail_seq(s->mail);
    double ping = now_ms();
    while (ok && !s->stop) {
        long cur = mail_seq(s->mail);
        if (cur != last) {
            last = cur;
            char b[96];
            int n = snprintf(b, sizeof(b), "data: {\"total\":%d,\"seq\":%ld}\n\n", mail_count(s->mail), cur);
            ok = send_all(rq->fd, b, (size_t)n);
            ping = now_ms();
        } else if (now_ms() - ping > 15000) {
            ok = send_all(rq->fd, ": ping\n\n", 8);
            ping = now_ms();
        }
        SvPoll pf = { rq->fd, 1, 0 };                   // il browser ha chiuso (o ha mandato altro): basta
        if (ok && sv_poll(&pf, 1, 50) > 0) break;
    }
    atomic_fetch_sub(&g_mail_sse, 1);
}

static int peer_same_user(sock_t fd, bool unix_sock, const char* ip, int port, int local_port);   // (P4.21, più avanti)
static int sock_local_port(sock_t fd);

// http://localhost:PORTA/.segvault/... (o la pagina principale senza index): rimando alla stessa pagina su SV_ADMIN_HOST,
// solo per chi è su questo computer, su un host locale e non su un sito. false = non è il caso (si continua)
static bool admin_moved(SvServer* s, const Request* rq, Response* rs, const char* path) {
    if (!client_is_local(rq) || rq->site[0] || (rq->host[0] && !is_loopback_host(rq->host))) return false;
    // la porta dell'Host (quella che il browser usa), altrimenti quella del server
    char port[16] = "";
    const char* c = rq->host[0] == '[' ? strstr(rq->host, "]:") : strrchr(rq->host, ':');
    if (c) snprintf(port, sizeof(port), "%.10s", c + (rq->host[0] == '[' ? 2 : 1));
    else if (!rq->https) snprintf(port, sizeof(port), "%d", s->port);
    bool keepq = path == rq->path && rq->query[0];          // la stessa pagina: anche la query
    char loc[1500];
    snprintf(loc, sizeof(loc), "Location: %s://%s%s%s%.1000s%s%.400s\r\nCache-Control: no-store\r\n", rq->https ? "https" : "http",
             SV_ADMIN_HOST, port[0] ? ":" : "", port, path, keepq ? "?" : "", keepq ? rq->query : "");
    set_own_headers(rs, loc);
    rs->status = 302;
    rs->content_type = "text/plain; charset=utf-8";
    jb_lit(&rs->body, "The SegVault admin pages moved to http://" SV_ADMIN_HOST "/.segvault/\n");
    return true;
}

// intestazioni di ogni pagina di amministrazione (più quelle della pagina, per esempio il CSP sandbox di una email):
// non incorniciabili da altre origini, nessun Referer verso fuori, niente cache
static void admin_headers(Response* rs) {
    char h[2048];
    snprintf(h, sizeof(h), "%.1500sX-Frame-Options: SAMEORIGIN\r\nContent-Security-Policy: frame-ancestors 'self'\r\n"
             "Referrer-Policy: no-referrer\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n", rs->extra_headers ? rs->extra_headers : "");
    set_own_headers(rs, h);
}

static void admin_page(Response* rs, int status, const char* title, const char* msg) {
    rs->status = status;
    rs->content_type = "text/html; charset=utf-8";
    jb_lit(&rs->body, "<!doctype html><meta charset=utf-8><title>SegVault</title><style>body{font:15px system-ui,sans-serif;"
                      "max-width:640px;margin:60px auto;padding:0 20px;color:#222}code{background:#f2f2f2;padding:2px 5px;border-radius:4px}</style><h1>");
    jb_raw(&rs->body, title, strlen(title));
    jb_lit(&rs->body, "</h1><p>");
    jb_raw(&rs->body, msg, strlen(msg));
    jb_lit(&rs->body, "</p>");
}

// GET /.segvault/login?code=...&next=...: un link monouso (sv_server_admin_link) lascia il cookie di sessione
static void admin_login(SvServer* s, Request* rq, Response* rs) {
    char code[64] = "", next[600] = "";
    query_param(rq->query, "code", code, sizeof(code));
    query_param(rq->query, "next", next, sizeof(next));
    if (strcmp(rq->method, "GET") || !code[0] || !admin_code_take(s, code)) {
        admin_page(rs, 403, "This link has expired",
                   "Admin links work once and for 10 minutes. Open the admin pages again from the SegVault app "
                   "(Server panel), or ask the server for a new link: <code>POST /api/v1/admin-link</code> with <code>Authorization: Bearer</code> and the root password.");
        admin_headers(rs);
        return;
    }
    char ck[200];
    if (!admin_cookie_make(s, ck, sizeof(ck))) { json_error(rs, 500, "cannot create the session"); return; }
    if (strncmp(next, "/.segvault/", 11) || strpbrk(next, "\r\n\\") || strstr(next, "//")) snprintf(next, sizeof(next), "/.segvault/");
    char h[1200];
    snprintf(h, sizeof(h), "Set-Cookie: sv_admin=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000%s\r\nLocation: %s\r\n",
             ck, rq->https ? "; Secure" : "", next);
    set_own_headers(rs, h);
    rs->status = 303;
    rs->content_type = "text/plain; charset=utf-8";
    jb_lit(&rs->body, "signed in\n");
    admin_headers(rs);
}

// richieste su SV_ADMIN_HOST: solo da questo computer, solo con il cookie di sessione; le modifiche (POST, DELETE)
// vogliono anche Origin uguale, Sec-Fetch-Site same-origin (se il browser lo manda) e X-SegVault-Admin
static void admin_route(SvServer* s, Request* rq, Response* rs) {
    if (!admin_request(rq)) { json_error(rs, 403, "the SegVault admin pages answer only on this computer"); return; }
    if (!strcmp(rq->path, "/.segvault/login")) { admin_login(s, rq, rs); return; }
    // programmi e test automatici (l'API della posta da Playwright, pytest): il segreto come token. Un browser non
    // aggiunge Authorization da un'altra origine senza preflight, quindi niente CSRF e niente altri controlli
    const char* sec = s->token ? s->token : s->root_pw;
    bool bearer = sec && rq->auth[0] && !strncasecmp(rq->auth, "Bearer ", 7) && secret_equal(rq->auth + 7, sec);
    if (!bearer && (!rq->admin_cookie[0] || !admin_ok(s, rq))) {
        admin_page(rs, 401, "Sign in to SegVault",
                   "Open the admin pages from the SegVault app (Server panel), or use the link printed by "
                   "<code>segvault-server</code> when it starts. A new link: <code>POST /api/v1/admin-link</code> with the root password.");
        admin_headers(rs);
        return;
    }
    bool get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    if (!get && !bearer) {
        bool same = rq->origin[0] && ((!strncmp(rq->origin, "http://", 7) && !strcasecmp(rq->origin + 7, rq->host)) ||
                                      (!strncmp(rq->origin, "https://", 8) && !strcasecmp(rq->origin + 8, rq->host)));
        if (!same || (rq->fetch_site[0] && strcmp(rq->fetch_site, "same-origin")) || !rq->admin_hdr) {
            json_error(rs, 403, "changes come only from the SegVault admin pages (Origin, Sec-Fetch-Site, X-SegVault-Admin)");
            admin_headers(rs);
            return;
        }
    }
    if (!strcmp(rq->path, "/")) {
        set_own_headers(rs, "Location: /.segvault/\r\n");
        rs->status = 302;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "moved\n");
        return;
    }
    if (!strcmp(rq->path, "/.segvault/mail") || !strncmp(rq->path, "/.segvault/mail/", 16)) {
        if (!s->mail) { json_error(rs, 404, "the mail catcher is off (start the server with --mail-port 1025)"); admin_headers(rs); return; }
        if (!strcmp(rq->path, "/.segvault/mail/api/events")) {
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            mail_events(s, rq, rs);
            return;
        }
        const char* ct = NULL;
        const char* xh = NULL;
        int st = mail_web(s->mail, rq->method, rq->path + 15, rq->query, &rs->body, &ct, &xh);
        if (st == 0 || st == 405) { free(rs->body.data); memset(&rs->body, 0, sizeof(rs->body)); json_error(rs, st ? 405 : 404, st ? "method not allowed" : "not found"); admin_headers(rs); return; }
        rs->status = st;
        rs->content_type = ct;
        rs->extra_headers = xh;
        admin_headers(rs);
        return;
    }
    if (!strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11)) { dashboard(s, rs); admin_headers(rs); return; }
    json_error(rs, 404, "not found (the admin pages are under /.segvault/)");
}

static void route(SvServer* s, Request* rq, Response* rs) {
    size_t apl = strlen(s->api);
    bool api = apl && !strncmp(rq->path, s->api, apl) && (rq->path[apl] == '\0' || rq->path[apl] == '/');
    const char* sub = api ? rq->path + apl : NULL;
    // con un sito PHP, /api/v1/utenti di Laravel è del sito: solo i percorsi dell'API restano a SegVault
    if (api && s->php && !api_route(sub)) { api = false; sub = NULL; }
    // P4.12: da un tunnel pubblico solo il sito: né l'API del database né le pagine di amministrazione
    if (rq->tunneled && (api || !strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11))) {
        json_error(rs, 403, "not available through a public share (only the site is shared)");
        return;
    }
    if (api) rs->svc = "api";

    // endpoint salvato: va cercato prima dei controlli (uno pubblico non chiede token né origine)
    bool ep = api && !strncmp(sub, "/endpoints/", 11) && sub[11];
    bool ep_public = false;
    char* ep_sql = NULL;
    char ep_db[128] = "", ep_user[64] = "";
    if (api && !strncmp(sub, "/endpoints", 10) && (sub[10] == '\0' || sub[10] == '/')) {
        query_param(rq->query, "database", ep_db, sizeof(ep_db));
        if (!ep_db[0] && s->default_db) snprintf(ep_db, sizeof(ep_db), "%s", s->default_db);
        if (!ep_db[0] || !valid_ident(ep_db)) { json_error(rs, 400, "add ?database=name (or start the server with --database)"); return; }
    }
    if (ep) {
        const char* name = sub + 11;
        if (!valid_ident(name)) { json_error(rs, 404, "endpoint not found"); return; }
        char err[400];
        int f = endpoint_lookup(s, ep_db, name, &ep_sql, &ep_public, ep_user, sizeof(ep_user), err, sizeof(err));
        if (f == -2) { json_error(rs, 403, "endpoint '%s': %s", name, err); return; }
        if (f < 0) { json_error(rs, 404, "%s", err); return; }
        if (f == 0) { json_error(rs, 404, "endpoint '%s' not found in database '%s'", name, ep_db); return; }
    }

    const char* bad_origin = api && !ep_public ? origin_problem(s, rq) : NULL;
    if (bad_origin) { free(ep_sql); json_error(rs, 403, "%s", bad_origin); return; }

    if (!strcmp(rq->method, "OPTIONS") && (api || !s->php)) {   // preflight CORS (con PHP lo gestisce lo script)
        rs->status = 204;
        free(ep_sql);
        rs->extra_headers = ep_public ?
                            "Access-Control-Allow-Origin: *\r\n"
                            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: Content-Type\r\n"
                            "Access-Control-Max-Age: 600\r\n" :
                            "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: Content-Type, Authorization, X-SegVault-Session\r\n"
                            "Access-Control-Max-Age: 600\r\n";
        return;
    }
    if (api && !strcmp(sub, "/health")) {
        rs->status = 200;
        jb_lit(&rs->body, "{\"ok\":true,\"server\":\"SegVault\",\"version\":\"" SV_VERSION_STR "\"}");
        return;
    }
    if (api && !ep_public) {
        // token = accesso completo; utente e password (Basic) = i permessi di quell'utente
        const char* a = rq->auth;
        const char* secret = s->token ? s->token : s->root_pw;
        bool bearer = secret && !strncasecmp(a, "Bearer ", 7) && secret_equal(a + 7, secret);
        // P4.21: password di root senza token: l'API da un altro utente del sistema (sicuro: la connessione è sua)
        // vuole la password come token; lo stesso utente, o chi non si riconosce (Windows), come prima
        bool other_user = s->root_pw && !s->token && !bearer && rq->client && rq->peer_local_port > 0 &&
                          peer_same_user(-1, false, rq->client, rq->client_port, rq->peer_local_port) == 0;
        // 2026-12-06: dal browser (Origin, o Sec-Fetch-Site diverso da "none") con la password di root ci vuole la
        // credenziale anche dallo stesso utente del sistema: un browser lo è, e la pagina può essere il sito alla radice
        // di localhost (la cartella web), il cui JavaScript (un plugin, un pacchetto npm, un XSS) leggeva e scriveva ogni
        // database con una fetch della stessa origine. I programmi (curl, script, backend) non mandano queste
        // intestazioni: per loro vale ancora il proprietario. Modalità aperta (--open): come prima
        bool browser = rq->origin[0] || (rq->fetch_site[0] && strcasecmp(rq->fetch_site, "none"));
        if (browser && s->root_pw && !s->token && !bearer) other_user = true;
        if (!strncasecmp(a, "Basic ", 6)) {
            double wait = 0;
            if (!basic_login(s, a + 6, rq->client, rq->user, sizeof(rq->user), &wait)) {
                if (wait > 0) {
                    static _Thread_local char ra[48];
                    snprintf(ra, sizeof(ra), "Retry-After: %.0f\r\n", wait / 1000.0 + 0.999);
                    rs->extra_headers = ra;
                    json_error(rs, 429, "too many wrong passwords for this user: try again in %.0f s", wait / 1000.0 + 0.999);
                } else {
                    rs->extra_headers = "WWW-Authenticate: Basic realm=\"SegVault\"\r\n";
                    json_error(rs, 401, "wrong user or password");
                }
                free(ep_sql);
                return;
            }
        } else if (!bearer && (s->token || s->cfg.require_login || rq->site[0] || other_user)) {
            // sull'indirizzo di un sito l'API chiede sempre una credenziale, anche senza --token / --users (CR-A2):
            // la modalità aperta vale solo per l'indirizzo del server (localhost), non per le pagine dei siti
            if (rq->site[0] && !s->token && !s->cfg.require_login && !other_user) {
                json_error(rs, 403, "the SegVault API is not available on a site's address: use http://localhost:%d%s", s->port, s->api);
                free(ep_sql);
                return;
            }
            rs->extra_headers = s->cfg.require_login ? "WWW-Authenticate: Basic realm=\"SegVault\"\r\n" : "WWW-Authenticate: Bearer\r\n";
            json_error(rs, 401, s->cfg.require_login ? "log in: send \"Authorization: Basic base64(user:password)\"%s"
                                                     : other_user ? "this server has a root password and the request comes from a browser "
                                                                    "or another user of the computer: send \"Authorization: Bearer <root password>\"%s"
                                                     : "missing or wrong token (send \"Authorization: Bearer <token>\")%s",
                       s->token && s->cfg.require_login ? " or the token" : "");
            free(ep_sql);
            return;
        }
    }
    if (api) {
        rs->svc = "api";
        rs->extra_headers = "Cache-Control: no-store\r\n";
        if (!strcmp(sub, "/status")) {
            SvStats st;
            sv_server_stats(s, &st);
            rs->status = 200;
            jb_printf(&rs->body, "{\"ok\":true,\"version\":\"" SV_VERSION_STR "\",\"uptime_s\":%.0f,\"requests\":%lld,"
                      "\"errors\":%lld,\"rows_sent\":%lld,\"connections\":%d,\"busy\":%s,\"timeout_ms\":%d}",
                      st.uptime_s, st.requests, st.errors, st.rows_sent, st.connections, st.busy ? "true" : "false",
                      s->cfg.timeout_ms);
            return;
        }
        if (!strcmp(sub, "/metrics")) {                     // formato di testo di Prometheus (P2.12)
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            metrics_text(s, &rs->body);
            rs->status = 200;
            rs->content_type = "text/plain; version=0.0.4; charset=utf-8";
            return;
        }
        if (ep) {
            if (strcmp(rq->method, "GET") && strcmp(rq->method, "POST")) { free(ep_sql); json_error(rs, 405, "use GET or POST"); return; }
            if (ep_public) rs->extra_headers = "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n";
            handle_endpoint(s, rq, rs, sub + 11, ep_db, ep_sql, ep_user);
            free(ep_sql);
            return;
        }
        if (!strcmp(sub, "/endpoints")) {
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            handle_endpoint_list(s, rq, rs, ep_db);
            return;
        }
        if (!strncmp(sub, "/sessions", 9) && (sub[9] == '\0' || sub[9] == '/')) {
            handle_sessions(s, rq, rs, sub + 9);
            return;
        }
        if (!strcmp(sub, "/query")) {
            if (strcmp(rq->method, "POST")) { json_error(rs, 405, "use POST"); return; }
            handle_query(s, rq, rs);
            return;
        }
        if (!strcmp(sub, "/admin-link")) {                 // un link monouso per le pagine di amministrazione
            if (strcmp(rq->method, "POST")) { json_error(rs, 405, "use POST"); return; }
            if (!client_is_local(rq)) { json_error(rs, 403, "admin links are given only to this computer"); return; }
            // sempre con il segreto (anche dallo stesso utente del sistema: un browser lo è, e il JavaScript di un sito su
            // localhost non deve poter entrare nelle pagine di amministrazione); senza segreto (--open) come il resto
            const char* sec = s->token ? s->token : s->root_pw;
            if (sec && !(rq->auth[0] && !strncasecmp(rq->auth, "Bearer ", 7) && secret_equal(rq->auth + 7, sec))) {
                rs->extra_headers = "WWW-Authenticate: Bearer\r\n";
                json_error(rs, 401, "send \"Authorization: Bearer <root password or token>\" (file root-password of the data folder)");
                return;
            }
            char url[400];
            if (!sv_server_admin_link(s, NULL, url, sizeof(url))) { json_error(rs, 500, "cannot create the link"); return; }
            rs->status = 200;
            rs->content_type = "application/json";
            jb_lit(&rs->body, "{\"ok\":true,\"url\":");
            jb_str(&rs->body, url);
            jb_lit(&rs->body, ",\"valid_seconds\":600}");
            return;
        }
        if (!strncmp(sub, "/databases", 10) && (sub[10] == '\0' || sub[10] == '/')) {
            if (strcmp(rq->method, "GET") && strcmp(rq->method, "HEAD")) { json_error(rs, 405, "use GET"); return; }
            handle_catalog(s, rq->user, sub + 10, rs);
            return;
        }
        json_error(rs, 404, "unknown endpoint %s", rq->path);
        return;
    }
    if (rq->admin_host) { admin_route(s, rq, rs); return; }
    // le vecchie URL delle pagine di amministrazione (http://localhost:PORTA/.segvault/...): un rimando alla loro origine,
    // mai dati. Sugli host dei siti /.segvault è un percorso come un altro del sito
    if ((!strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11)) && admin_moved(s, rq, rs, rq->path)) return;
    if (no_site_here(rq)) { no_site_page(s, rq, rs); return; }   // NOME.localhost senza quel sito: non il cruscotto
    if (rq->root) { handle_web(s, rq, rs); return; }
    if (!strcmp(rq->path, "/") && admin_moved(s, rq, rs, "/.segvault/")) return;
    if (apl) json_error(rs, 404, "not found (the API is under %s)", s->api);
    else json_error(rs, 404, "not found");
}

// ── lettura della richiesta ─────────────────────────────────────

static void set_timeout(sock_t fd, int ms) {
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof(t));
#else
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

// valore di un'intestazione senza spazi intorno; false se non entra in out (troncato: la richiesta va
// rifiutata con 431, mai usata con un valore tagliato)
// valore del cookie name dall'intestazione Cookie ("a=1; sv_admin=...; b=2"); niente se manca o è troppo lungo
static void cookie_value(const char* v, const char* name, char* out, size_t outsz) {
    size_t nl = strlen(name);
    for (const char* c = v; *c; ) {
        while (*c == ' ' || *c == '\t' || *c == ';') c++;
        size_t k = strcspn(c, ";");
        if (k > nl && !strncmp(c, name, nl) && c[nl] == '=') {
            size_t vl = k - nl - 1;
            while (vl && (c[nl + 1 + vl - 1] == ' ' || c[nl + 1 + vl - 1] == '\r' || c[nl + 1 + vl - 1] == '\n')) vl--;
            if (vl < outsz) { memcpy(out, c + nl + 1, vl); out[vl] = '\0'; }
            return;
        }
        c += k;
    }
}

static bool header_value(const char* line, char* out, size_t outsz) {
    while (*line == ' ' || *line == '\t') line++;
    size_t l = strlen(line);
    while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) l--;
    bool fits = l < outsz;
    if (!fits) l = outsz - 1;
    memcpy(out, line, l);
    out[l] = '\0';
    return fits;
}

// nome di un'intestazione: token di RFC 9110 (niente spazi: "Transfer-Encoding : chunked" è un'altra cosa
// per ogni proxy, la via del request smuggling)
static bool header_name_ok(const char* n) {
    if (!*n) return false;
    for (; *n; n++) {
        unsigned char c = (unsigned char)*n;
        if (!(isalnum(c) || strchr("!#$%&'*+-.^_`|~", c))) return false;
    }
    return true;
}

// Accept-Encoding: "gzip, deflate, br" / "gzip;q=0.5" / "*;q=0.1" / "gzip;q=0" (= rifiutato)
static bool accepts_gzip(const char* v) {
    while (*v) {
        while (*v == ' ' || *v == ',') v++;
        const char* tok = v;
        while (*v && *v != ',' && *v != ';' && *v != ' ') v++;
        size_t tl = (size_t)(v - tok);
        double q = 1.0;
        while (*v && *v != ',') {
            if ((*v == 'q' || *v == 'Q') && v[1] == '=') q = atof(v + 2);
            v++;
        }
        if (((tl == 4 && !strncasecmp(tok, "gzip", 4)) || (tl == 1 && *tok == '*')) && q > 0) return true;
    }
    return false;
}

// 0 = ok, -1 = connessione chiusa / errore, altrimenti codice HTTP d'errore
static int parse_head(SvServer* s, char* head, Request* rq) {
    char* line_end = strstr(head, "\r\n");
    if (!line_end) return 400;
    *line_end = '\0';
    // destinazione oltre 8 KB: 414 (prima veniva tagliata a 4095 byte, la query string a 2047)
    {
        const char* sp1 = strchr(head, ' ');
        const char* t0 = sp1 ? sp1 + 1 : NULL;
        while (t0 && *t0 == ' ') t0++;
        size_t tl = t0 ? strcspn(t0, " ") : 0;
        if (tl >= sizeof(rq->uri)) return 414;
    }
    char target[8192];                          // (sullo stack: un buffer per thread costava a ogni connessione, P2.16)
    char version[16];
    if (sscanf(head, "%15s %8191s %15s", rq->method, target, version) != 3) return 400;
    if (strncmp(version, "HTTP/1.", 7)) return 400;
    rq->http10 = !strcmp(version, "HTTP/1.0");
    rq->keep_alive = !rq->http10;
    snprintf(rq->uri, sizeof(rq->uri), "%s", target);
    char* qm = strchr(target, '?');
    if (qm) { *qm = '\0'; snprintf(rq->query, sizeof(rq->query), "%s", qm + 1); }
    if (strlen(target) >= sizeof(rq->path)) return 414;
    if (target[0] != '/' || url_decode(target, strlen(target), rq->path, sizeof(rq->path), false) < 0) return 400;

    char* p = line_end + 2;
    while (*p) {
        char* e = strstr(p, "\r\n");
        if (!e) break;
        *e = '\0';
        char* colon = strchr(p, ':');
        if (!colon) return 400;                                  // riga senza ':'
        {
            *colon = '\0';
            if (!header_name_ok(p)) return 400;
            const char* v = colon + 1;
            char val[512];
            header_value(v, val, sizeof(val));
            if (!strcasecmp(p, "Content-Length")) {
                char* end;
                unsigned long long cl = strtoull(val, &end, 10);
                if (end == val || *end || val[0] == '-') return 400;
                if (rq->has_length && cl != rq->content_length) return 400;   // due valori diversi: richiesta ambigua
                rq->has_length = true;
                rq->content_length = (size_t)cl;
                if (cl > s->cfg.max_body) return 413;
            } else if (!strcasecmp(p, "Transfer-Encoding")) {
                if (strcasecmp(val, "chunked")) return 501;      // gzip, deflate, ...: non supportati
                if (rq->chunked) return 400;
                rq->chunked = true;
            }
            else if (!strcasecmp(p, "Connection")) {
                // "close", "keep-alive", "Upgrade", "keep-alive, Upgrade" (Firefox)
                for (const char* t = val; *t; ) {
                    while (*t == ' ' || *t == ',') t++;
                    size_t tl = strcspn(t, ", ");
                    if (tl == 5 && !strncasecmp(t, "close", 5)) rq->keep_alive = false;
                    else if (tl == 10 && !strncasecmp(t, "keep-alive", 10)) rq->keep_alive = true;
                    else if (tl == 7 && !strncasecmp(t, "upgrade", 7)) rq->upgrade = true;
                    t += tl;
                }
            }
            else if (!strcasecmp(p, "Content-Type"))  { if (!header_value(v, rq->content_type, sizeof(rq->content_type))) return 431; }
            else if (!strcasecmp(p, "Authorization")) { if (!header_value(v, rq->auth, sizeof(rq->auth))) return 431; }
            else if (!strcasecmp(p, "X-SegVault-Session")) { if (!header_value(v, rq->session, sizeof(rq->session))) return 431; }
            else if (!strcasecmp(p, "Origin"))        { if (!header_value(v, rq->origin, sizeof(rq->origin))) return 431; }
            else if (!strcasecmp(p, "Cookie"))        cookie_value(v, "sv_admin", rq->admin_cookie, sizeof(rq->admin_cookie));
            else if (!strcasecmp(p, "Sec-Fetch-Site")) header_value(v, rq->fetch_site, sizeof(rq->fetch_site));
            else if (!strcasecmp(p, "X-SegVault-Admin")) rq->admin_hdr = true;
            else if (!strcasecmp(p, "Host"))          { if (!header_value(v, rq->host, sizeof(rq->host))) return 431; }
            else if (!strcasecmp(p, "Range"))         { if (!header_value(v, rq->range, sizeof(rq->range))) return 431; }
            else if (!strcasecmp(p, "If-None-Match")) header_value(v, rq->if_none_match, sizeof(rq->if_none_match));   // solo cache: tagliato = nessuna corrispondenza
            else if (!strcasecmp(p, "If-Modified-Since")) header_value(v, rq->if_modified_since, sizeof(rq->if_modified_since));
            else if (!strcasecmp(p, "Accept-Encoding")) rq->accept_gzip = accepts_gzip(val);
            // P4.12: un tunnel pubblico entra da 127.0.0.1 (cloudflared, ngrok sullo stesso computer): le sue richieste
            // sono di Internet. Cloudflare aggiunge Cf-Connecting-Ip / Cf-Ray; ngrok e gli altri X-Forwarded-For con
            // l'indirizzo del visitatore. Falsificarle da qui fa solo perdere accesso
            else if (!strcasecmp(p, "Cf-Connecting-Ip") || !strcasecmp(p, "Cf-Ray")) rq->tunneled = true;
            else if (!strcasecmp(p, "X-Forwarded-For")) {
                const char* f = val;
                while (*f == ' ') f++;
                if (*f && strncmp(f, "127.", 4) && strncmp(f, "::1", 3) && strncasecmp(f, "localhost", 9)) rq->tunneled = true;
            }
        }
        p = e + 2;
    }
    // Content-Length e chunked insieme: due lunghezze possibili, la via del "request smuggling"
    if (rq->chunked && rq->has_length) return 400;
    if (!strcmp(rq->method, "POST") && !rq->has_length && !rq->chunked) return 411;
    return 0;
}

typedef struct {
    char*  data;
    size_t len, cap;
} InBuf;

// legge finché in buf c'è almeno need byte; false su chiusura/timeout
// il buffer cresce con i dati arrivati (al massimo raddoppiando), non subito fino a need: 64 richieste che
// dichiarano 16 MB senza mandarli non riservano più 1 GB
static bool fill(sock_t fd, InBuf* in, size_t need, atomic_int* stop) {
    double t0 = now_ms();
    size_t len0 = in->len;
    while (in->len < need) {
        if (*stop) return false;
        // corpo che arriva più piano di MIN_BODY_RATE (dopo BODY_GRACE_MS): la connessione si chiude, non
        // tiene un posto per minuti mandando un byte ogni tanto (slowloris sul corpo, P2.4)
        double el = now_ms() - t0;
        if (el > BODY_GRACE_MS && (double)(in->len - len0) < (el / 1000.0) * MIN_BODY_RATE) return false;
        if (in->cap < in->len + 4097) {                    // almeno 4 KB liberi, al massimo 1 MB oltre i dati
            size_t nc = in->cap ? in->cap * 2 : 8192;
            if (nc > in->len + 1 + (1u << 20)) nc = in->len + 1 + (1u << 20);
            if (nc < in->len + 4097) nc = in->len + 4097;
            char* nd = realloc(in->data, nc);
            if (!nd) return false;
            in->data = nd;
            in->cap = nc;
        }
        size_t room = in->cap - 1 - in->len;
        int r = (int)recv(fd, in->data + in->len, room > (1u << 30) ? (1 << 30) : (int)room, 0);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            return false;
        }
        in->len += (size_t)r;
    }
    in->data[in->len] = '\0';
    return true;
}

// ── corpi grandi su disco (P2.4) ────────────────────────────────
// Un corpo oltre SPOOL_MIN non viene accumulato in memoria: arriva a blocchi in un file temporaneo già
// cancellato (nessun nome resta su disco), poi chi lo usa (FastCGI, CGI, proxy, API) lo legge da una mappa in
// sola lettura del file. Le pagine sono cache del file, non memoria del processo: 64 upload da 100 MB non
// costano 6,4 GB di RSS. La mappa termina con un '\0' come il corpo in memoria (alcune API lo leggono come C
// string).
#define SPOOL_MIN ((size_t)1 << 20)

typedef struct {
    char*  map;
    size_t maplen;
#ifdef _WIN32
    HANDLE file, mapping;
#endif
} Spool;

static void spool_free(Spool* sp) {
    if (!sp->map) return;
#ifdef _WIN32
    UnmapViewOfFile(sp->map);
    CloseHandle(sp->mapping);
    CloseHandle(sp->file);
#else
    munmap(sp->map, sp->maplen);
#endif
    memset(sp, 0, sizeof(*sp));
}

#ifndef _WIN32
static bool write_full(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}
#endif

// legge il corpo di cl byte: i primi `have` sono già in `pre`, il resto arriva da fd. false = connessione
// chiusa, troppo lenta (MIN_BODY_RATE) o errore del file temporaneo
static bool spool_body(sock_t fd, const char* pre, size_t have, size_t cl, atomic_int* stop, Spool* sp) {
    memset(sp, 0, sizeof(*sp));
    if (have > cl) have = cl;
#ifdef _WIN32
    char dir[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "svb", 0, path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (f == INVALID_HANDLE_VALUE) { DeleteFileA(path); return false; }
    #define SPOOL_WRITE(buf, n) (WriteFile(f, (buf), (DWORD)(n), &wr, NULL) && wr == (DWORD)(n))
    DWORD wr;
#else
    const char* td = getenv("TMPDIR");
    char path[1100];
    snprintf(path, sizeof(path), "%s/segvault-body-XXXXXX", td && td[0] == '/' ? td : "/tmp");
    int f = mkostemp(path, O_CLOEXEC);
    if (f < 0) return false;
    unlink(path);                                   // nessun nome: il file sparisce con l'ultimo descrittore
    #define SPOOL_WRITE(buf, n) (write_full(f, (buf), (n)))
#endif
    bool ok = have == 0 || SPOOL_WRITE(pre, have);
    size_t got = have;
    double t0 = now_ms();
    // P2.16: dal heap, non per thread (i _Thread_local grandi si azzeravano in ogni thread nuovo: ~200 KB per connessione)
    enum { CHUNK = 64 * 1024 };
    char* chunk = got < cl ? malloc(CHUNK) : NULL;
    if (got < cl && !chunk) ok = false;
    while (ok && got < cl) {
        if (*stop) { ok = false; break; }
        double el = now_ms() - t0;
        if (el > BODY_GRACE_MS && (double)(got - have) < (el / 1000.0) * MIN_BODY_RATE) { ok = false; break; }
        size_t want = cl - got < CHUNK ? cl - got : CHUNK;
        int r = (int)recv(fd, chunk, (int)want, 0);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            ok = false;
            break;
        }
        ok = SPOOL_WRITE(chunk, (size_t)r);
        got += (size_t)r;
    }
    free(chunk);
    ok = ok && SPOOL_WRITE("", 1);                  // il '\0' finale
    #undef SPOOL_WRITE
    if (ok) {
        sp->maplen = cl + 1;
#ifdef _WIN32
        sp->file = f;
        sp->mapping = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
        sp->map = sp->mapping ? (char*)MapViewOfFile(sp->mapping, FILE_MAP_READ, 0, 0, sp->maplen) : NULL;
        if (!sp->map) { if (sp->mapping) CloseHandle(sp->mapping); ok = false; }
#else
        void* m = mmap(NULL, sp->maplen, PROT_READ, MAP_SHARED, f, 0);
        if (m == MAP_FAILED) ok = false;
        else sp->map = (char*)m;
        close(f);                                   // la mappa tiene vivo il file
#endif
    }
    if (!ok) {
#ifdef _WIN32
        CloseHandle(f);
#else
        if (!sp->map) close(f);
#endif
        memset(sp, 0, sizeof(*sp));
    }
    return ok;
}

// una voce del registro (richieste HTTP, query del protocollo MySQL, messaggi della posta)
static void log_entry(SvServer* s, const char* client, const char* svc, const char* method, const char* path,
                      const char* detail, const char* user, int status, double ms, long long rows) {
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    int sv = SVC_OTHER;
    for (int i = 0; i < SVC_N; i++) if (!strcmp(svc, SVC_NAME[i])) sv = i;
    int cls = status >= 100 && status < 600 ? status / 100 - 1 : 5;
    int lb = 0;
    while (lb < LAT_N && ms > LAT_LE[lb]) lb++;
    mx_lock(&s->conn_mx);
    s->n_requests++;
    if (status >= 400) s->n_errors++;
    s->n_rows += rows;
    s->m_req[sv][cls]++;
    s->m_lat[sv][lb]++;
    s->m_lat_sum[sv] += ms;
    SvLogEntry* e = &s->log[(s->n_requests - 1) % SV_LOG_MAX];
    memset(e, 0, sizeof(*e));
    e->seq = s->n_requests;
    strftime(e->when, sizeof(e->when), "%H:%M:%S", &tmv);
    snprintf(e->method, sizeof(e->method), "%.7s", method);
    one_line(e->path, sizeof(e->path), path);
    snprintf(e->client, sizeof(e->client), "%s", client);
    one_line(e->detail, sizeof(e->detail), detail);
    snprintf(e->user, sizeof(e->user), "%s", user ? user : "");
    snprintf(e->svc, sizeof(e->svc), "%s", svc);
    e->status = status;
    e->ms = ms;
    long long sec = (long long)((now_ms() - s->started_ms) / 1000.0);
    SvBucket* b = &s->series[sec % SV_SERIES_MAX];
    if (b->sec != sec) { memset(b, 0, sizeof(*b)); b->sec = sec; }
    b->requests++;
    if (status >= 400) b->errors++;
    b->total_ms += ms;
    if (ms > b->max_ms) b->max_ms = ms;
    b->rows += rows;
    mx_unlock(&s->conn_mx);
    // le richieste HTTP hanno già la loro riga su stderr; query MySQL e messaggi della posta qui
    if (!s->cfg.quiet && (!strcmp(svc, "mysql") || !strcmp(svc, "mail"))) {
        char one[200];
        one_line(one, sizeof(one), path);
        fprintf(stderr, "[%s] %s %s -> %s (%.1f ms)\n", svc, client, one, detail, ms);
    }
}

static void log_request(SvServer* s, const char* client, const Request* rq, const Response* rs, double ms) {
    log_entry(s, client, rs->svc ? rs->svc : "web", rq->method, rq->path, rs->detail, rq->user, rs->status, ms, rs->rows);
}

// posizione di "\r\n" in in->data a partire da pos (i dati possono contenere byte zero)
static size_t find_crlf(const InBuf* in, size_t pos) {
    for (size_t i = pos; i + 1 < in->len; i++) if (in->data[i] == '\r' && in->data[i + 1] == '\n') return i;
    return (size_t)-1;
}

// corpo "Transfer-Encoding: chunked" che inizia a in->data[pos]: decodificato in out,
// *end = primo byte dopo il corpo. 0 = ok, -1 = connessione chiusa, altrimenti codice HTTP
static int read_chunked(SvServer* s, Conn* c, InBuf* in, size_t pos, JsonBuf* out, size_t* end) {
    for (;;) {
        size_t le;
        while ((le = find_crlf(in, pos)) == (size_t)-1) {
            if (in->len - pos > 1024) return 400;               // riga della dimensione troppo lunga
            if (!fill(c->fd, in, in->len + 1, &s->stop)) return -1;
        }
        char* q = in->data + pos;
        size_t size = 0;
        int digits = 0;
        for (; q < in->data + le && isxdigit((unsigned char)*q); q++, digits++) {
            if (digits >= 15) return 413;
            size = size * 16 + (size_t)(isdigit((unsigned char)*q) ? *q - '0' : (tolower((unsigned char)*q) - 'a' + 10));
        }
        if (!digits || (q < in->data + le && *q != ';' && *q != ' ' && *q != '\t')) return 400;   // ";estensione" ignorata
        pos = le + 2;
        if (size == 0) {                                        // ultimo pezzo: eventuali trailer, poi riga vuota
            for (;;) {
                while ((le = find_crlf(in, pos)) == (size_t)-1) {
                    if (in->len - pos > s->max_header) return 431;
                    if (!fill(c->fd, in, in->len + 1, &s->stop)) return -1;
                }
                bool empty = le == pos;
                pos = le + 2;
                if (empty) break;
            }
            *end = pos;
            return 0;
        }
        if (out->len + size > s->cfg.max_body) return 413;
        if (!fill(c->fd, in, pos + size + 2, &s->stop)) return -1;
        if (in->data[pos + size] != '\r' || in->data[pos + size + 1] != '\n') return 400;
        jb_raw(out, in->data + pos, size);
        if (out->oom) return 413;
        pos += size + 2;
    }
}


// ── reverse proxy (siti --site nome=http://host:porta) ─────────

static bool hop_header(const char* line, size_t nl) {
    static const char* const H[] = { "Connection", "Keep-Alive", "Proxy-Connection", "Transfer-Encoding", "Content-Length",
                                     "TE", "Trailer", "Upgrade", "Proxy", "X-Forwarded-For", "X-Forwarded-Proto",
                                     "X-Forwarded-Host", "X-Forwarded-Port", "X-Real-IP" };
    for (size_t i = 0; i < sizeof(H) / sizeof(H[0]); i++)
        if (strlen(H[i]) == nl && !strncasecmp(line, H[i], nl)) return true;
    return false;
}

static void proxy_log(SvServer* s, Conn* c, Request* rq, int status, double t0, const char* detail) {
    Response lr = { .status = status, .svc = "proxy" };
    snprintf(lr.detail, sizeof(lr.detail), "%s", detail);
    double ms = now_ms() - t0;
    if (!s->cfg.quiet) {
        char lh[200], lu[300];
        one_line(lh, sizeof(lh), rq->host);
        one_line(lu, sizeof(lu), rq->uri);
        fprintf(stderr, "[segvault-server] %s %s %s%s -> %d (proxy, %.1f ms)\n", c->client, rq->method, lh, lu, status, ms);
    }
    log_request(s, c->client, rq, &lr, ms);
}

// true = la connessione del client resta aperta per la prossima richiesta
static bool proxy_request(SvServer* s, Conn* c, InBuf* in, Request* rq, size_t used, double t0) {
    const Site* st = rq->proxy;
    JsonBuf h = {0};
    jb_printf(&h, "%s %s HTTP/1.1\r\n", rq->method, rq->uri);
    char upgrade[128] = "", xff[512] = "";
    for (char* line = rq->headers; line && *line; ) {
        char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        char* colon = memchr(line, ':', l);
        if (colon && colon > line) {
            size_t nl = (size_t)(colon - line);
            if (nl == 7 && !strncasecmp(line, "Upgrade", 7)) {
                const char* v = colon + 1;
                while (*v == ' ') v++;
                snprintf(upgrade, sizeof(upgrade), "%.*s", (int)(line + l - v), v);
            }
            if (nl == 15 && !strncasecmp(line, "X-Forwarded-For", 15)) {
                const char* v = colon + 1;
                while (*v == ' ') v++;
                snprintf(xff, sizeof(xff), "%.*s, ", (int)(line + l - v) > 400 ? 400 : (int)(line + l - v), v);
            }
            if (!hop_header(line, nl)) { jb_raw(&h, line, l); jb_lit(&h, "\r\n"); }
        }
        line = e ? e + 2 : NULL;
    }
    jb_printf(&h, "X-Forwarded-For: %s%s\r\nX-Forwarded-Proto: %s\r\nX-Real-IP: %s\r\n", xff, c->client,
              rq->https ? "https" : "http", c->client);
    if (rq->host[0]) jb_printf(&h, "X-Forwarded-Host: %s\r\n", rq->host);
    jb_printf(&h, "X-Forwarded-Port: %d\r\n", rq->https ? rq->https_port : s->port);
    if (rq->body_len || rq->has_length) jb_printf(&h, "Content-Length: %llu\r\n", (unsigned long long)rq->body_len);
    bool up = rq->upgrade && upgrade[0];
    if (up) jb_printf(&h, "Connection: Upgrade\r\nUpgrade: %s\r\n\r\n", upgrade);
    else jb_lit(&h, "Connection: close\r\n\r\n");
    if (h.oom) { free(h.data); return false; }

    // con un Upgrade il client può aver già mandato i primi messaggi: vanno al backend
    const char* early = up && in->len > used ? in->data + used : NULL;
    size_t early_len = early ? in->len - used : 0;
    PxResult pr;
    char err[256] = "";
    // la risposta del backend non ha limiti di tempo per il client (eventi, download lenti)
    set_timeout(c->fd, 0);
    int r = px_forward(c->fd, st->phost, st->pport, h.data, h.len, rq->body, rq->body_len, early, early_len,
                       !strcmp(rq->method, "HEAD"), rq->keep_alive && !s->stop, &s->stop, &pr, err, sizeof(err));
    set_timeout(c->fd, IDLE_TIMEOUT_MS);
    free(h.data);
    char detail[300];
    if (r < 0) {
        Response rs = {0};
        rs.close = !rq->keep_alive || s->stop;
        JsonBuf* b = &rs.body;
        page_start(b, "502 Bad Gateway");
        jb_lit(b, "<h1>The dev server is not answering</h1><p class=\"sub\">");
        html_esc(b, rq->site);
        jb_printf(b, " is served by <code>http://%s:%d</code>: ", st->phost, st->pport);
        html_esc(b, err);
        jb_lit(b, ".</p><p>Start it (for example <code>npm run dev</code>, <code>php artisan serve</code>, "
                  "<code>python manage.py runserver</code>) and reload this page.</p></main></body></html>");
        rs.status = 502;
        rs.content_type = "text/html; charset=utf-8";
        rs.extra_headers = "Cache-Control: no-store\r\nRetry-After: 1\r\n";
        bool sent = send_response(s, c->fd, rq, &rs);
        free(rs.body.data);
        snprintf(detail, sizeof(detail), "proxy %s:%d: %s", st->phost, st->pport, err);
        proxy_log(s, c, rq, 502, t0, detail);
        if (up) in->len = used;                 // i byte in anticipo non servono più
        return sent && !rs.close && !up;
    }
    snprintf(detail, sizeof(detail), "proxy %s:%d%s", st->phost, st->pport, pr.status == 101 ? " (websocket)" : "");
    proxy_log(s, c, rq, pr.status, t0, detail);
    if (pr.status == 101) in->len = used;
    return pr.keep_alive && !s->stop;
}

// risponde a una richiesta della connessione; false = connessione da chiudere
static bool serve_one(SvServer* s, Conn* c, InBuf* in) {
    // intestazione: fino a \r\n\r\n, entro HEADER_DEADLINE_MS dal primo byte (un client che manda un byte
    // ogni 14 s non tiene più occupato un posto per sempre: slowloris)
    char* hend = NULL;
    double hfirst = in->len ? now_ms() : 0;
    // keep-alive in attesa della prossima richiesta: con il budget HTTP pieno la si può chiudere (take_slot, P2.16)
    bool idle = !in->len && c->slot >= 0 && s->conn_idle;
    if (idle) atomic_store(&s->conn_idle[c->slot], (long long)now_ms() + 1);
    while (!(hend = in->data ? strstr(in->data, "\r\n\r\n") : NULL)) {
        bool late = hfirst > 0 && now_ms() - hfirst > HEADER_DEADLINE_MS;
        if (in->len >= s->max_header || late) {
            Response rs = { .close = true };
            if (late) json_error(&rs, 408, "request headers not received in time");
            else json_error(&rs, 431, "request headers too large");
            send_response(s, c->fd, NULL, &rs);
            free(rs.body.data);
            return false;
        }
        bool got = fill(c->fd, in, in->len + 1, &s->stop);
        if (idle) {
            long long t = atomic_load(&s->conn_idle[c->slot]);
            idle = false;
            if (t < 0 || !atomic_compare_exchange_strong(&s->conn_idle[c->slot], &t, 0)) return false;   // chiusa da take_slot
        }
        if (!got) return false;
        if (!hfirst) hfirst = now_ms();
    }
    if (idle) { long long t = atomic_load(&s->conn_idle[c->slot]); if (t > 0) atomic_compare_exchange_strong(&s->conn_idle[c->slot], &t, 0); }
    size_t head_len = (size_t)(hend - in->data) + 4;
    if (head_len > s->max_header) {               // arrivate tutte insieme, ma oltre il limite: 431 lo stesso
        Response rs = { .close = true };
        json_error(&rs, 431, "request headers too large");
        send_response(s, c->fd, NULL, &rs);
        free(rs.body.data);
        return false;
    }
    double t0 = now_ms();
    Request rq;
    memset(&rq, 0, sizeof(rq));
    char saved = in->data[head_len - 2];
    in->data[head_len - 2] = '\0';              // la testata termina con l'ultimo \r\n
    rq.client = c->client;
    rq.client_port = c->client_port;
    rq.peer_local_port = s->root_pw && !c->tls && !c->https && !c->unix_sock ? sock_local_port(c->fd) : 0;
    rq.fd = c->fd;
    rq.https = c->https;
    rq.https_port = s->https_port;
    {                                            // tutte le intestazioni servono a PHP (HTTP_*) e al proxy
        const char* first = strstr(in->data, "\r\n");
        rq.headers = first ? strdup(first + 2) : NULL;
    }
    int perr = parse_head(s, in->data, &rq);
    in->data[head_len - 2] = saved;
    Response rs = {0};
    snprintf(rs.client, sizeof(rs.client), "%s", c->client);
    if (perr) {
        rs.close = true;
        json_error(&rs, perr, "%s", perr == 413 ? "request body too large" :
                                    perr == 411 ? "a Content-Length header (or a chunked body) is required" :
                                    perr == 501 ? "unsupported Transfer-Encoding (only chunked)" :
                                    perr == 414 ? "request target longer than 8 KB" :
                                    perr == 431 ? "a request header is too long" : "malformed request");
        send_response(s, c->fd, &rq, &rs);
        free(rs.body.data);
        free(rq.headers);
        return false;
    }
    size_t used;                                 // byte della richiesta in in->data (intestazione + corpo)
    JsonBuf chunked = {0};
    Spool spool = {0};
    char after = 0;
    if (rq.chunked) {
        int cerr = read_chunked(s, c, in, head_len, &chunked, &used);
        if (cerr) {
            free(chunked.data);
            if (cerr > 0) {
                rs.close = true;
                json_error(&rs, cerr, "%s", cerr == 413 ? "request body too large" : "malformed chunked body");
                send_response(s, c->fd, &rq, &rs);
                free(rs.body.data);
            }
            free(rq.headers);
            return false;
        }
        jb_raw(&chunked, "", 1);                 // terminatore (il corpo resta di chunked.len - 1 byte)
        if (chunked.oom) { free(chunked.data); free(rq.headers); return false; }
        rq.body = chunked.data;
        rq.body_len = rq.content_length = chunked.len - 1;
        rq.has_length = true;
    } else if (rq.content_length > SPOOL_MIN) {  // corpo grande: su disco mentre arriva, non in memoria
        size_t inbody = in->len - head_len < rq.content_length ? in->len - head_len : rq.content_length;
        if (!spool_body(c->fd, in->data + head_len, inbody, rq.content_length, &s->stop, &spool)) {
            free(rq.headers);
            return false;
        }
        // i byte del corpo già letti escono dal buffer: resta l'intestazione e, dopo, l'eventuale richiesta seguente
        memmove(in->data + head_len, in->data + head_len + inbody, in->len - head_len - inbody);
        in->len -= inbody;
        in->data[in->len] = '\0';
        used = head_len;
        after = in->data[used];
        rq.body = spool.map;
        rq.body_len = rq.content_length;
    } else {
        if (!fill(c->fd, in, head_len + rq.content_length, &s->stop)) { free(rq.headers); return false; }
        used = head_len + rq.content_length;
        after = in->data[used];
        in->data[used] = '\0';
        rq.body = in->data + head_len;
        rq.body_len = rq.content_length;
    }

    resolve_site(s, &rq);
    if (rq.proxy) {                              // sito servito da un dev server: la richiesta passa a lui
        if (!rq.chunked) in->data[used] = after; // il corpo ha la sua lunghezza; i byte dopo vanno inoltrati intatti
        bool keep = proxy_request(s, c, in, &rq, used, t0);
        free(chunked.data);
        spool_free(&spool);
        free(rq.headers);
        if (!keep) return false;
        memmove(in->data, in->data + used, in->len - used);
        in->len -= used;
        in->data[in->len] = '\0';
        return true;
    }
    route(s, &rq, &rs);
    rs.close = rs.close || !rq.keep_alive || s->stop || (rs.streamed && rq.http10);
    if (!rq.chunked) in->data[used] = after;
    free(chunked.data);
    spool_free(&spool);
    rq.body = NULL;
    bool sent = rs.streamed ? true : send_response(s, c->fd, &rq, &rs);
    double ms = now_ms() - t0;
    if (!s->cfg.quiet) {
        char lp[300];
        one_line(lp, sizeof(lp), rq.path);                // il percorso decodificato: niente byte di controllo
        fprintf(stderr, "[segvault-server] %s %s %s -> %d (%llu bytes, %.1f ms)\n",
                c->client, rq.method, lp, rs.status, (unsigned long long)rs.body.len, ms);
    }
    if (strcmp(rq.method, "OPTIONS")) log_request(s, c->client, &rq, &rs, ms);
    free(rs.body.data);
    free(rs.own_headers);
    if (rs.file) fclose(rs.file);
    free(rq.headers);
    if (!sent || rs.close) return false;
    // richieste in coda (pipelining): si sposta il resto all'inizio
    memmove(in->data, in->data + used, in->len - used);
    in->len -= used;
    in->data[in->len] = '\0';
    return true;
}

static void serve_connection(Conn* c) {
    InBuf in = {0};
    set_timeout(c->fd, IDLE_TIMEOUT_MS);
    db_set_lock_wait_hooks(lock_wait_leave, lock_wait_enter, c->s);
    // connessione dal ponte TLS: "SVTLS <segreto> <ip> <porta>\r\n" prima della richiesta
    SvServer* s = c->s;
    if (s->tls && !strncmp(c->client, "127.", 4)) {
        if (!fill(c->fd, &in, 6, &s->stop)) { free(in.data); return; }
        if (!memcmp(in.data, "SVTLS ", 6)) {
            size_t e;
            while ((e = find_crlf(&in, 0)) == (size_t)-1) {
                if (in.len > 300 || !fill(c->fd, &in, in.len + 1, &s->stop)) { free(in.data); return; }
            }
            char sec[80] = "", ip[64] = "";
            int port = 0;
            in.data[e] = '\0';
            if (sscanf(in.data + 6, "%79s %63s %d", sec, ip, &port) != 3 || !secret_equal(sec, s->tls_secret)) { free(in.data); return; }
            c->https = true;
            snprintf(c->client, sizeof(c->client), "%s", ip);
            c->client_port = port;
            memmove(in.data, in.data + e + 2, in.len - e - 2);
            in.len -= e + 2;
            in.data[in.len] = '\0';
        }
    }
    while (serve_one(c->s, c, &in)) {}          // keep-alive: una richiesta dopo l'altra
    free(in.data);
}

// ── protocollo MySQL ────────────────────────────────────────────
// Una connessione MySQL è una sessione del motore (database e transazione propri), con l'utente
// del login. Ogni comando prende il motore come una richiesta HTTP (exec_mx).

typedef struct { uint8_t* p; size_t n; uint8_t seq; } MyPkt;

// legge un pacchetto (anche spezzato in più parti da 16 MB); false su chiusura o errore
// come fill(), anche attraverso TLS
static bool my_fill(SvServer* s, Conn* c, InBuf* in, size_t need) {
    if (!c->mytls) return fill(c->fd, in, need, &s->stop);
    while (in->len < need) {
        if (s->stop) return false;
        if (in->cap < need + 1) {
            size_t nc = in->cap ? in->cap : 8192;
            while (nc < need + 1) nc *= 2;
            char* nd = realloc(in->data, nc);
            if (!nd) return false;
            in->data = nd;
            in->cap = nc;
        }
        size_t room = in->cap - 1 - in->len;
        int r = tls_read(c->mytls, in->data + in->len, room > (1u << 30) ? (1 << 30) : (int)room);
        if (r <= 0) return false;
        in->len += (size_t)r;
    }
    in->data[in->len] = '\0';
    return true;
}

static bool my_read(SvServer* s, Conn* c, InBuf* in, MyPkt* out, size_t max) {
    size_t total = 0;
    uint8_t* buf = NULL;
    for (;;) {
        if (!my_fill(s, c, in, 4)) { free(buf); return false; }
        const uint8_t* h = (const uint8_t*)in->data;
        size_t len = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
        out->seq = h[3];
        if (total + len > max) { free(buf); return false; }
        if (!my_fill(s, c, in, 4 + len)) { free(buf); return false; }
        uint8_t* nb = realloc(buf, total + len + 1);
        if (!nb) { free(buf); return false; }
        buf = nb;
        memcpy(buf + total, in->data + 4, len);
        total += len;
        memmove(in->data, in->data + 4 + len, in->len - 4 - len);
        in->len -= 4 + len;
        if (len < 0xffffff) break;
    }
    buf[total] = 0;
    out->p = buf;
    out->n = total;
    return true;
}

static bool my_send_bytes(Conn* c, const char* p, size_t n) {
    return c->mytls ? tls_write(c->mytls, p, n) : send_all(c->fd, p, n);
}

// i pacchetti riversati su file (resultset grandi, P1.14) prima di quelli in memoria
static bool my_send(Conn* c, MwOut* o) {
    bool ok = !o->oom && !o->spill_err;
    if (o->spill) {
        FILE* f = (FILE*)o->spill;
        char* buf = malloc(1 << 16);                     // (non per thread: P2.16)
        if (!buf) ok = false;
        rewind(f);
        size_t got;
        while (ok && (got = fread(buf, 1, 1 << 16, f)) > 0) ok = my_send_bytes(c, buf, got);
        if (ferror(f)) ok = false;
        free(buf);
        fclose(f);
        o->spill = NULL;
    }
    o->spill_err = false;
    ok = ok && my_send_bytes(c, (const char*)o->p, o->n);
    o->n = 0;
    return ok;
}

// righe di una SELECT a blocchi verso il client (P1.14): pacchetti nel buffer, oltre 4 MB su file temporaneo
typedef struct { MwOut* o; const char* db; unsigned st; } MySink;
static bool my_sink_begin(void* ud, const QueryResult* r) {
    MySink* m = ud;
    mw_resultset_head(m->o, r, m->db, m->st);
    return !m->o->oom;
}
static bool my_sink_rows(void* ud, const QueryResult* r) {
    MySink* m = ud;
    mw_resultset_rows(m->o, r);
    return !m->o->oom && mw_spill(m->o, (size_t)4 << 20);
}

// codice d'errore MySQL dal messaggio (i driver ne usano alcuni: 1062 duplicato, 1146 tabella, ...)
static unsigned my_errcode(const char* m, const char** state) {
    *state = "HY000";
    if (strstr(m, "Access denied")) { *state = "42000"; return 1142; }
    if (strstr(m, "Deadlock found")) { *state = "40001"; return 1213; }
    if (strstr(m, "Lock wait timeout")) { *state = "HY000"; return 1205; }
    if (strstr(m, "NOWAIT is set")) { *state = "HY000"; return 3572; }   // (ER_LOCK_NOWAIT)
    if (strstr(m, "Duplicate") || strstr(m, "duplicate") || strstr(m, "UNIQUE")) { *state = "23000"; return 1062; }
    if (strstr(m, "FOREIGN KEY") || strstr(m, "foreign key")) { *state = "23000"; return 1452; }
    if (strstr(m, "cannot be NULL") || strstr(m, "NOT NULL")) { *state = "23000"; return 1048; }
    if (strstr(m, "Unknown column")) { *state = "42S22"; return 1054; }
    if (strstr(m, "Unknown database") || strstr(m, "Database not found") || strstr(m, "database not found")) { *state = "42000"; return 1049; }
    if ((strstr(m, "Table") || strstr(m, "table")) && strstr(m, "not found")) { *state = "42S02"; return 1146; }
    if (strstr(m, "already exists")) { *state = "42S01"; return 1050; }
    if (strstr(m, "Expected") || strstr(m, "Unexpected") || strstr(m, "syntax")) { *state = "42000"; return 1064; }
    return 1105;
}

// USE `db` per un nome mandato dal client (handshake, COM_CHANGE_USER, COM_INIT_DB): intero o niente. Con
// "%.63s" un nome più lungo veniva troncato e la sessione finiva in un altro database; un backtick nel nome
// usciva dalle virgolette. Il risultato è quello di db_execute (errore "Unknown database" se il nome non va)
static QueryResult* my_use_db(const char* name) {
    char use[SV_MAX_NAME_LEN + 16];
    if (!sv_name_ok(name) || strlen(name) >= SV_MAX_NAME_LEN) {
        QueryResult* r = calloc(1, sizeof(QueryResult));   // (il nome non si ripete: può avere caratteri di controllo)
        if (r) snprintf(r->error, sizeof(r->error), "Unknown database (invalid name)");
        return r;
    }
    snprintf(use, sizeof(use), "USE `%s`", name);
    return db_execute(use);
}

static void my_error(MwOut* o, const char* msg) {
    const char* st;
    unsigned code = my_errcode(msg, &st);
    mw_err(o, code, st, msg);
}

// login col protocollo MySQL: utenti di SegVault; "root" col token = accesso completo; server senza token né
// --users = locale e aperto: qualunque nome entra come root.
//   mysql_native_password: solo per chi ha il verificatore SHA1(SHA1(pw)) (IDENTIFIED WITH mysql_native_password)
//   caching_sha2_password (MySQL 8): accesso veloce da SHA256(SHA256(pw)) in memoria; altrimenti accesso
//   completo con la password in chiaro, ammessa solo su TLS o socket Unix, altrimenti cifrata con la chiave
//   RSA del server (il client la chiede col byte 0x02)
// 1 = dentro (user = nome, "" per root), 0 = no, -1 = no con un messaggio in msg; la risposta d'errore la manda
// chi chiama, quella di successo intermedia (0x03) questa funzione
// porta locale di un socket TCP (0 = non nota)
static int sock_local_port(sock_t fd) {
    struct sockaddr_in a;
    socklen_t l = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (fd == BAD_SOCK || getsockname(fd, (struct sockaddr*)&a, &l) != 0 || a.sin_family != AF_INET) return 0;
    return ntohs(a.sin_port);
}
static int my_local_port(const Conn* c) { return sock_local_port(c->fd); }

static bool open_mode(SvServer* s) { return !s->token && !s->root_pw && !s->cfg.require_login; }

// P4.21: il client è lo stesso utente del sistema operativo del server? 1 sì, 0 no, -1 non si sa (Windows, TCP fuori
// da Linux, connessione non trovata). Socket Unix: SO_PEERCRED / getpeereid. TCP locale su Linux: la riga della
// connessione in /proc/net/tcp (indirizzo e porta del client = suo lato locale) dà l'utente proprietario.
// SEGVAULT_TEST_OWNER_UID (solo per i test) finge un altro proprietario del server
#ifndef _WIN32
static long owner_uid(void) {
    const char* t = getenv("SEGVAULT_TEST_OWNER_UID");
    return t && *t ? atol(t) : (long)geteuid();
}
#endif
static int peer_same_user(sock_t fd, bool unix_sock, const char* ip, int port, int local_port) {
#ifdef _WIN32
    (void)fd; (void)unix_sock; (void)ip; (void)port; (void)local_port;
    return -1;
#else
    if (unix_sock) {
#ifdef __linux__
        struct ucred cr;
        socklen_t l = sizeof(cr);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) != 0) return -1;
        return (long)cr.uid == owner_uid();
#else
        uid_t u; gid_t g;
        if (getpeereid(fd, &u, &g) != 0) return -1;
        return (long)u == owner_uid();
#endif
    }
#ifdef __linux__
    struct in_addr a;
    if (!ip || inet_pton(AF_INET, ip, &a) != 1 || (ntohl(a.s_addr) >> 24) != 127 || port <= 0 || local_port <= 0) return -1;
    FILE* f = fopen("/proc/net/tcp", "r");
    if (!f) return -1;
    char want[32], line[512];
    snprintf(want, sizeof(want), "%08X:%04X", (unsigned)a.s_addr, (unsigned)port);   // ordine dei byte della macchina
    int r = -1;
    while (fgets(line, sizeof(line), f)) {
        char loc[64], rem[64];
        unsigned st;
        long uid;
        if (sscanf(line, " %*d: %63s %63s %x %*s %*s %*s %ld", loc, rem, &st, &uid) != 4) continue;
        const char* rp = strchr(rem, ':');
        if (strcasecmp(loc, want) || !rp || strtol(rp + 1, NULL, 16) != local_port) continue;
        r = uid == owner_uid();
        break;
    }
    fclose(f);
    return r;
#else
    (void)ip; (void)port; (void)local_port;
    return -1;
#endif
#endif
}

static bool token_native_ok(const char* token, const uint8_t scramble[20], const uint8_t* resp, size_t rlen) {
    uint8_t a[20], b[20];
    auth_sha1(token, strlen(token), a);
    auth_sha1(a, 20, b);
    uint8_t buf[40], x[20], cand[20], chk[20];
    memcpy(buf, scramble, 20);
    memcpy(buf + 20, b, 20);
    auth_sha1(buf, 40, x);
    if (rlen != 20) return false;
    for (int i = 0; i < 20; i++) cand[i] = resp[i] ^ x[i];
    auth_sha1(cand, 20, chk);
    return !memcmp(chk, b, 20);
}

static bool const_eq(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned d = (unsigned)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

// accesso completo di caching_sha2_password: legge la password (in chiaro su canale sicuro, o cifrata RSA)
static int my_sha2_full(SvServer* s, Conn* c, InBuf* in, MwOut* o, const char* uname, bool root_tok,
                        const uint8_t scramble[20], char* msg, size_t msz) {
    static const uint8_t full = 0x04;
    mw_auth_more(o, &full, 1);
    MyPkt pk;
    if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
    o->seq = (uint8_t)(pk.seq + 1);
    char pw[600];
    pw[0] = '\0';
    bool secure = c->mytls || c->unix_sock;
    if (pk.n == 1 && pk.p[0] == 0x02 && !secure) {             // il client chiede la chiave pubblica
        free(pk.p);
        const char* pem = tls_rsa_public_pem();
        if (!pem) {
            snprintf(msg, msz, "Authentication requires a secure connection: connect with TLS (--https) or over the "
                               "Unix socket, or install OpenSSL 3 so SegVault can offer an RSA key");
            return -1;
        }
        mw_auth_more(o, pem, strlen(pem));
        if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
        o->seq = (uint8_t)(pk.seq + 1);
        uint8_t plain[600];
        int n = tls_rsa_decrypt(pk.p, pk.n, plain, sizeof(plain) - 1);
        free(pk.p);
        if (n <= 0) return 0;
        for (int i = 0; i < n; i++) plain[i] ^= scramble[i % 20];      // password + '\0', XOR col nonce
        size_t l = strnlen((const char*)plain, (size_t)n);
        if (l >= sizeof(pw)) return 0;
        memcpy(pw, plain, l);
        pw[l] = '\0';
        memset(plain, 0, sizeof(plain));
    } else if (secure) {                                          // password in chiaro + '\0'
        size_t l = strnlen((const char*)pk.p, pk.n);
        if (l >= sizeof(pw)) { free(pk.p); return 0; }
        memcpy(pw, pk.p, l);
        pw[l] = '\0';
        memset(pk.p, 0, pk.n);
        free(pk.p);
    } else {                                                      // password in chiaro su TCP: rifiutata
        free(pk.p);
        snprintf(msg, msz, "Authentication requires a secure connection");
        return -1;
    }
    int r = root_tok ? (const_eq(pw, s->token ? s->token : s->root_pw) ? 1 : 0) : (db_login(uname, pw) ? 1 : 0);
    memset(pw, 0, sizeof(pw));
    return r;
}

static int my_login(SvServer* s, Conn* c, InBuf* in, MwOut* o, const MwLogin* lg, const uint8_t scramble[20],
                    char* user, size_t un, char* msg, size_t msz) {
    user[0] = msg[0] = '\0';
    uint8_t resp[64];
    size_t rlen = lg->auth_len < sizeof(resp) ? lg->auth_len : sizeof(resp);
    memcpy(resp, lg->auth, rlen);
    const char* plugin = lg->plugin[0] ? lg->plugin : "mysql_native_password";
    const char* secret = s->token ? s->token : s->root_pw;     // token, o password di root (P4.21)
    bool root_tok = secret && !strcmp(lg->user, "root");
    // P4.21: con la password di root lo stesso utente del sistema entra senza, come nella modalità aperta
    bool owner = s->root_pw && !s->cfg.require_login &&
                 peer_same_user(c->fd, c->unix_sock, c->client, c->client_port, c->unix_sock ? 0 : my_local_port(c)) == 1;
    bool open = (open_mode(s) || owner) && (!root_tok || owner);
    bool sha2 = !strcmp(plugin, "caching_sha2_password");
    bool native = !strcmp(plugin, "mysql_native_password");
    // verificatore da usare: native se il client lo usa e l'utente ce l'ha (o è root col token), altrimenti sha2
    bool use_native = open ? !sha2 : root_tok ? !sha2 : (native && db_user_has_native(lg->user));
    if ((use_native && !native) || (!use_native && !sha2)) {     // il client passa all'altro metodo
        mw_auth_switch_to(o, use_native ? "mysql_native_password" : "caching_sha2_password", scramble);
        MyPkt pk;
        if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
        o->seq = (uint8_t)(pk.seq + 1);
        rlen = pk.n < sizeof(resp) ? pk.n : sizeof(resp);
        memcpy(resp, pk.p, rlen);
        free(pk.p);
    }
    int r;
    bool full = false;
    if (open) r = 1;
    else if (use_native) r = root_tok ? (token_native_ok(secret, scramble, resp, rlen) ? 1 : 0)
                                      : (db_login_native(lg->user, scramble, resp, rlen) == 1 ? 1 : 0);
    else if (rlen == 0) r = 0;                                    // password vuota: nessun utente ce l'ha
    else {
        if (root_tok) {
            uint8_t st2[32];
            auth_sha2_stage2(secret, st2);
            r = auth_sha2_check(st2, scramble, resp, rlen) ? 1 : 0;
        } else r = db_login_sha2(lg->user, scramble, resp, rlen);
        if (r == -2) {
            full = true;
            r = my_sha2_full(s, c, in, o, lg->user, root_tok, scramble, msg, msz);
        }
    }
    // caching_sha2, accesso veloce riuscito: 0x03 prima dell'OK (dopo l'accesso completo arriva solo l'OK)
    if (r == 1 && !use_native && !full) {
        static const uint8_t fast_ok = 0x03;
        mw_auth_more(o, &fast_ok, 1);
    }
    if (r == 1 && !open && !root_tok) snprintf(user, un, "%s", lg->user);
    return r;
}

static bool my_enter(SvServer* s, DbSession* ds) {
    exec_begin(s);
    for (double w0 = now_ms();;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter_hold(ds)) return true;     // il motore resta preso fino a my_leave
        exec_end(s);
        if (now_ms() - w0 >= SESSION_WAIT_MS || s->stop) return false;
        db_session_wait(seq, 200);
        exec_begin(s);
    }
}

static void my_leave(SvServer* s, DbSession* ds) {
    db_session_leave_release(ds);
    exec_end(s);
}

static unsigned my_status(bool autocommit) {
    return (in_transaction() ? MW_STATUS_IN_TRANS : 0) | (autocommit ? MW_STATUS_AUTOCOMMIT : 0);
}

// ── SHOW PROCESSLIST / KILL ──────────────────────────────────────
// Ogni connessione MySQL ha la sua voce (sotto conn_mx); cancel è il suo flag di annullamento, guardato dalle
// scansioni del motore del suo thread (sv_scan_set_cancel). Si gestiscono senza entrare nel motore: la
// connessione da fermare può essere proprio quella che lo sta usando.
typedef struct MyProc {
    bool       used, busy, kill_conn;
    uint32_t   id;
    char       user[64], host[64], db[64];
    double     since;                   // inizio del comando in corso (o della connessione)
    char       info[200];               // istruzione in corso
    atomic_int cancel;
} MyProc;

// (il database è quello della sessione della connessione: db_current_database() prendeva il motore in
// esclusiva, così ogni comando aspettava le letture in corso delle altre connessioni, e dava la sessione attiva)
static void proc_begin(SvServer* s, Conn* c, DbSession* ds, const char* sql) {
    if (!s->procs) return;
    MyProc* p = &s->procs[c->slot];
    char cd[SV_MAX_NAME_LEN];
    db_session_db(ds, cd, sizeof(cd));
    mx_lock(&s->conn_mx);
    p->busy = true;
    p->since = now_ms();
    one_line(p->info, sizeof(p->info), sql ? sql : "");
    snprintf(p->db, sizeof(p->db), "%s", cd);
    atomic_store(&p->cancel, 0);
    mx_unlock(&s->conn_mx);
}

static void proc_end(SvServer* s, Conn* c) {
    if (!s->procs) return;
    mx_lock(&s->conn_mx);
    s->procs[c->slot].busy = false;
    s->procs[c->slot].info[0] = '\0';
    s->procs[c->slot].since = now_ms();
    mx_unlock(&s->conn_mx);
}

// KILL [QUERY | CONNECTION] id: amministratori (o root) su tutte, gli altri solo sulle proprie
static void my_kill(SvServer* s, Conn* c, MwOut* o, const char* user, uint32_t id, bool query_only) {
    bool admin = !user || !user[0] || auth_is_admin(user);
    int found = -1;
    bool allowed = false;
    mx_lock(&s->conn_mx);
    for (int i = 0; s->procs && i < s->nslots; i++)
        if (s->procs[i].used && s->procs[i].id == id) {
            found = i;
            allowed = admin || !strcmp(s->procs[i].user, user ? user : "");
            if (allowed) {
                atomic_store(&s->procs[i].cancel, 1);
                if (!query_only) { s->procs[i].kill_conn = true; if (s->conns[i] != BAD_SOCK) shutdown(s->conns[i], 2); }
            }
        }
    mx_unlock(&s->conn_mx);
    (void)c;
    if (found < 0) { char m[80]; snprintf(m, sizeof(m), "Unknown thread id: %u", id); mw_err(o, 1094, "HY000", m); }
    else if (!allowed) { char m[120]; snprintf(m, sizeof(m), "You are not owner of thread %u", id); mw_err(o, 1095, "HY000", m); }
    else mw_ok(o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
}

static void my_processlist(SvServer* s, MwOut* o, const char* user) {
    bool admin = !user || !user[0] || auth_is_admin(user);
    static const char* const N[] = { "Id", "User", "Host", "db", "Command", "Time", "State", "Info" };
    QueryResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    r.num_cols = 8;
    r.col_names = (char**)N;
    // una riga per connessione (P3.11: 256 al massimo e ~430 KB sullo stack; max_clients può essere di più)
    int cap = s->nslots > 0 ? s->nslots : 1;
    Row* rows = calloc((size_t)cap, sizeof(Row));
    char (*buf)[8][210] = malloc(sizeof(*buf) * (size_t)cap);
    if (!rows || !buf) { free(rows); free(buf); mw_err(o, 1037, "HY001", "Out of memory"); return; }
    const char* vals[8];
    int n = 0;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; s->procs && i < s->nslots && n < cap; i++) {
        MyProc* p = &s->procs[i];
        if (!p->used || (!admin && strcmp(p->user, user))) continue;
        snprintf(buf[n][0], 210, "%u", p->id);
        snprintf(buf[n][1], 210, "%s", p->user[0] ? p->user : "root");
        snprintf(buf[n][2], 210, "%s", p->host);
        snprintf(buf[n][3], 210, "%s", p->db);
        snprintf(buf[n][4], 210, "%s", p->busy ? "Query" : "Sleep");
        snprintf(buf[n][5], 210, "%.0f", (now - p->since) / 1000.0);
        snprintf(buf[n][6], 210, "%s", p->busy ? (atomic_load(&p->cancel) ? "killed" : "executing") : "");
        snprintf(buf[n][7], 210, "%s", p->busy ? p->info : "");
        n++;
    }
    mx_unlock(&s->conn_mx);
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 8; k++) vals[k] = buf[i][k];
        memset(&rows[i], 0, sizeof(rows[i]));
        db_row_set(&rows[i], 8, vals, NULL);
    }
    r.rows = rows;
    r.num_rows = n;
    mw_resultset(o, &r, "", MW_STATUS_AUTOCOMMIT);
    for (int i = 0; i < n; i++) free(rows[i].cells);
    free(rows);
    free(buf);
}

// "KILL ...", "SHOW [FULL] PROCESSLIST": true se gestita (risposta in o)
static bool my_admin_cmd(SvServer* s, Conn* c, MwOut* o, const char* sql, const char* user) {
    const char* p = sql;
    while (isspace((unsigned char)*p)) p++;
    if (!strncasecmp(p, "KILL", 4) && isspace((unsigned char)p[4])) {
        p += 4;
        while (isspace((unsigned char)*p)) p++;
        bool q = false;
        if (!strncasecmp(p, "QUERY", 5) && isspace((unsigned char)p[5])) { q = true; p += 5; }
        else if (!strncasecmp(p, "CONNECTION", 10) && isspace((unsigned char)p[10])) p += 10;
        while (isspace((unsigned char)*p)) p++;
        char* end;
        unsigned long id = strtoul(p, &end, 10);
        while (*end == ' ' || *end == ';') end++;
        if (end == p || *end) { mw_err(o, 1064, "42000", "Expected KILL [QUERY | CONNECTION] id"); return true; }
        my_kill(s, c, o, user, (uint32_t)id, q);
        return true;
    }
    if (!strncasecmp(p, "SHOW", 4) && isspace((unsigned char)p[4])) {
        p += 4;
        while (isspace((unsigned char)*p)) p++;
        if (!strncasecmp(p, "FULL", 4) && isspace((unsigned char)p[4])) { p += 4; while (isspace((unsigned char)*p)) p++; }
        if (!strncasecmp(p, "PROCESSLIST", 11)) {
            const char* e = p + 11;
            while (*e == ' ' || *e == ';') e++;
            if (!*e) { my_processlist(s, o, user); return true; }
        }
    }
    return false;
}

// COM_QUERY: le istruzioni una dopo l'altra; ogni risultato è un resultset o un OK
// (binary: risposta a COM_STMT_EXECUTE, righe in formato binario).
// *autocommit è quello della connessione: con SET autocommit = 0 la prima istruzione che
// modifica i dati apre una transazione, che resta aperta fino a COMMIT / ROLLBACK (come MySQL;
// le sole letture non la aprono, così una connessione che legge non blocca chi scrive)
// prep / lits: un prepared statement già analizzato e i valori dei suoi '?' (NULL = si esegue il testo)
static void my_query_ex(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit,
                        QueryResult** cursor, DbPrepared* prep, char* const* lits, int nlits);
static void my_query(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit) {
    my_query_ex(s, c, o, sql, user, binary, autocommit, NULL, NULL, NULL, 0);
}

// cursor != NULL (EXECUTE con cursore): un resultset non si manda, resta in *cursor per COM_STMT_FETCH
static void my_query_ex(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit,
                        QueryResult** cursor, DbPrepared* prep, char* const* lits, int nlits) {
    int len = (int)strlen(sql), cap = 32, nst;
    SqlRange* ranges = NULL;
    for (;;) {
        free(ranges);
        ranges = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!ranges) { mw_err(o, 1105, "HY000", "out of memory"); return; }
        nst = sql_split(sql, len, ranges, cap);
        if (nst < cap) break;
        cap *= 2;
    }
    int last = -1;
    for (int k = 0; k < nst; k++) if (ranges[k].has_code) last = k;
    if (last < 0) { mw_ok(o, 0, 0, my_status(*autocommit), NULL); free(ranges); return; }
    Response rs = {0};
    snprintf(rs.client, sizeof(rs.client), "%s", c->client);
    for (int k = 0; k <= last; k++) {
        if (!ranges[k].has_code) continue;
        int a = ranges[k].code_start, e = ranges[k].end;
        char saved = sql[e];
        sql[e] = '\0';
        unsigned more = k < last ? MW_STATUS_MORE_RESULTS : 0;
        const char* one = sql + a;
        int ac = mw_set_autocommit(one);
        if (ac >= 0) {                                     // SET autocommit = 1 conferma la transazione aperta
            sql[e] = saved;
            if (ac == 1 && in_transaction() && !db_commit()) { my_error(o, "Failed to commit"); break; }
            *autocommit = ac == 1;
            mw_ok(o, 0, 0, my_status(*autocommit) | more, NULL);
            continue;
        }
        int kind = mw_stmt_kind(one);
        if ((kind == MW_KIND_COMMIT || kind == MW_KIND_ROLLBACK) && !in_transaction()) {
            sql[e] = saved;                                // niente da confermare: in MySQL non è un errore
            mw_ok(o, 0, 0, my_status(*autocommit) | more, NULL);
            continue;
        }
        char pat[128];
        if (mw_is_show_status(one, pat, sizeof(pat))) {        // SHOW STATUS (DBeaver, Adminer, phpMyAdmin, ...)
            SvStats stt;
            sv_server_stats(s, &stt);
            char up[24], th[16], qs[24];
            snprintf(up, sizeof(up), "%.0f", stt.uptime_s);
            snprintf(th, sizeof(th), "%d", stt.connections);
            snprintf(qs, sizeof(qs), "%lld", stt.requests);
            // gli stessi numeri di /api/v1/metrics, coi nomi di MySQL / MariaDB (P2.12)
            DbEngineStats es;
            if (!db_engine_stats(&es)) memset(&es, 0, sizeof(es));
            char ev[11][24];
            snprintf(ev[0], 24, "%llu", es.pool_requests);
            snprintf(ev[1], 24, "%llu", es.pool_misses);
            snprintf(ev[2], 24, "%d", es.pool_frames);
            snprintf(ev[3], 24, "%d", es.pool_used);
            snprintf(ev[4], 24, "%llu", es.pages_written);
            snprintf(ev[5], 24, "%lld", es.wal_bytes);
            snprintf(ev[6], 24, "%llu", es.lock_waits);
            snprintf(ev[7], 24, "%llu", es.deadlocks);
            snprintf(ev[8], 24, "%d", es.open_transactions);
            snprintf(ev[9], 24, "%d", es.tables);
            snprintf(ev[10], 24, "%llu", es.checkpoints);
            const char* nm[] = { "Uptime", "Threads_connected", "Threads_running", "Questions", "Queries", "Ssl_cipher", "Ssl_version",
                                 "Max_used_connections", "Open_tables", "Com_select",
                                 "Innodb_buffer_pool_read_requests", "Innodb_buffer_pool_reads", "Innodb_buffer_pool_pages_total",
                                 "Innodb_buffer_pool_pages_data", "Innodb_buffer_pool_pages_flushed", "Innodb_os_log_written",
                                 "Innodb_row_lock_waits", "Innodb_deadlocks", "Open_transactions", "Opened_tables", "Innodb_checkpoints" };
            const char* vv[] = { up, th, "1", qs, qs, c->mytls ? tls_cipher(c->mytls) : "", c->mytls ? tls_version(c->mytls) : "",
                                 th, ev[9], "0", ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7], ev[8], ev[9], ev[10] };
            mw_name_values(o, nm, vv, (int)(sizeof(nm) / sizeof(nm[0])), pat, my_status(*autocommit) | more);
            sql[e] = saved;
            continue;
        }
        if (mw_client_noise(o, one, my_status(*autocommit) | more)) { sql[e] = saved; continue; }
        if (kind == MW_KIND_DML && !*autocommit && !in_transaction() && !db_begin()) {
            sql[e] = saved;
            my_error(o, "Failed to begin transaction");
            break;
        }
        double q0 = now_ms();
        // un solo statement già analizzato (COM_STMT_EXECUTE): l'albero coi valori, senza rianalizzare il testo
        QueryResult* r = prep && nst == 1 ? db_prepared_exec(prep, (const char* const*)lits, nlits) : NULL;
        char sink_db[128];
        const char* cdb0 = db_current_database();
        snprintf(sink_db, sizeof(sink_db), "%s", cdb0 ? cdb0 : "");
        MySink msink = { o, sink_db, my_status(*autocommit) | more };
        DbRowSink dsink = { &msink, my_sink_begin, my_sink_rows };
        if (!r) r = !binary && !cursor ? db_execute_stream(one, &dsink) : db_execute(one);
        audit_stmt(s, &rs, user, one, r);
        {                                       // registro: le query dell'app, una per riga
            char det[160];
            if (!r || !r->success) snprintf(det, sizeof(det), "%.150s", r ? r->error : "out of memory");
            else if (r->streamed) snprintf(det, sizeof(det), "%lld row%s", r->streamed_rows, r->streamed_rows == 1 ? "" : "s");
            else if (r->num_cols > 0) snprintf(det, sizeof(det), "%d row%s", r->num_rows, r->num_rows == 1 ? "" : "s");
            else snprintf(det, sizeof(det), "%lld affected", r->rows_affected > 0 ? r->rows_affected : 0);
            log_entry(s, c->client, "mysql", "SQL", one, det, user, r && r->success ? 200 : 500, now_ms() - q0,
                      r && r->success ? (r->streamed ? (int)r->streamed_rows : r->num_rows) : 0);
        }
        sql[e] = saved;
        bool timeout = exec_timed_out(s);
        if (!r || !r->success || timeout) {
            my_error(o, timeout ? "Query execution was interrupted (time limit)" : r ? r->error : "out of memory");
            db_result_free(r);
            break;
        }
        unsigned st = my_status(*autocommit) | more;
        if (r->streamed) {                                // righe già nel buffer / sul file: manca l'EOF finale
            mw_eof(o, st);
            db_result_free(r);
            continue;
        }
        const char* cur = db_current_database();
        if (r->num_cols > 0 && cursor && k == last) {
            // le righe si leggono dopo, forse con un altro database corrente: i tipi delle colonne dal database di adesso
            if (!r->source_db[0] && cur) snprintf(r->source_db, sizeof(r->source_db), "%s", cur);
            mw_cursor_open(o, r, cur ? cur : "", st);
            *cursor = r;
            continue;
        }
        if (r->num_cols > 0) { if (binary) mw_resultset_binary(o, r, cur ? cur : "", st); else mw_resultset(o, r, cur ? cur : "", st); }
        else mw_ok(o, (uint64_t)(r->rows_affected > 0 ? r->rows_affected : 0),
                   (uint64_t)(r->last_insert_id > 0 ? r->last_insert_id : 0), st, NULL);
        db_result_free(r);
    }
    free(ranges);
}

// P1.17: una sola SELECT, anche dentro una transazione, senza prendere il motore in esclusiva: in parallelo con le
// letture delle altre connessioni (prima ogni comando di ogni connessione aspettava tutti gli altri). false = non
// adatta (più istruzioni, non una SELECT semplice, FOR UPDATE, SERIALIZABLE...): o resta vuoto e il chiamante usa la
// via normale.
static bool my_query_ro(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, DbSession* ds, bool autocommit, bool binary,
                        DbPrepared* prep, char* const* lits, int nlits) {
    const char* p = sql;
    while (isspace((unsigned char)*p)) p++;
    if (strncasecmp(p, "SELECT", 6) || !(isspace((unsigned char)p[6]) || p[6] == '(')) return false;
    SqlRange rg[2];
    int len = (int)strlen(sql), nst = sql_split(sql, len, rg, 2), ncode = 0;
    for (int k = 0; k < nst; k++) if (rg[k].has_code) ncode++;
    if (nst >= 2 && ncode != 1) return false;                // più istruzioni: via normale (una dopo l'altra)
    // anche dentro una transazione (P1.17): la SELECT legge la vista della transazione accanto alle altre letture
    unsigned st = (db_session_in_transaction(ds) ? MW_STATUS_IN_TRANS : 0) | (autocommit ? MW_STATUS_AUTOCOMMIT : 0);
    if (mw_client_noise(o, sql, st)) return true;           // SELECT @@variabili; azzera anche gli avvisi dei SET
    char dbn[128];
    db_session_db(ds, dbn, sizeof(dbn));
    MySink msink = { o, dbn, st };
    DbRowSink dsink = { &msink, my_sink_begin, my_sink_rows };   // (protocollo binario: risultato intero)
    bool refused = false;
    double q0 = now_ms();
    QueryResult* r = NULL;
    if (prep) {                                               // l'albero già analizzato (P2.2), poi il testo
        r = db_session_read_prepared(ds, prep, (const char* const*)lits, nlits, user, s->cfg.timeout_ms, &refused);
        if (refused) { db_result_free(r); r = NULL; refused = false; prep = NULL; }
    }
    if (!prep) r = db_session_read(ds, sql, user, s->cfg.timeout_ms, binary ? NULL : &dsink, &refused);
    if (refused) { db_result_free(r); o->n = 0; return false; }
    if (!r || !r->success) {                                  // le letture riuscite non vanno nel registro di audit
        Response rs = {0};
        snprintf(rs.client, sizeof(rs.client), "%s", c->client);
        mx_lock(&s->exec_mx);                                 // il file di audit si scrive con exec_mx (raro: errori)
        audit_stmt(s, &rs, user, sql, r);
        mx_unlock(&s->exec_mx);
    }
    char det[160];
    if (!r || !r->success) snprintf(det, sizeof(det), "%.150s", r ? r->error : "out of memory");
    else if (r->streamed) snprintf(det, sizeof(det), "%lld row%s", r->streamed_rows, r->streamed_rows == 1 ? "" : "s");
    else snprintf(det, sizeof(det), "%d row%s", r->num_rows, r->num_rows == 1 ? "" : "s");
    log_entry(s, c->client, "mysql", "SQL", sql, det, user, r && r->success ? 200 : 500, now_ms() - q0,
              r && r->success ? (r->streamed ? (int)r->streamed_rows : r->num_rows) : 0);
    if (!r || !r->success) my_error(o, r ? r->error : "out of memory");
    else if (r->streamed) mw_eof(o, st);
    else if (r->num_cols > 0) { if (binary) mw_resultset_binary(o, r, dbn, st); else mw_resultset(o, r, dbn, st); }
    else mw_ok(o, 0, 0, st, NULL);
    db_result_free(r);
    return true;
}

// prepared statement di una connessione
typedef struct {
    uint32_t    id;
    char*       sql;
    int         nparams;
    uint8_t*    types;          // 2 byte per parametro, dall'ultimo EXECUTE che li ha mandati
    bool        types_set;
    MwLongData* ld;             // valori mandati con COM_STMT_SEND_LONG_DATA
    size_t      ld_total;       // byte arrivati per il prossimo EXECUTE, tutti i parametri (CR-M3)
    bool        ld_too_long;    // oltre max_body: il prossimo EXECUTE risponde 1153
    QueryResult* cur;           // cursore aperto (EXECUTE con CURSOR_TYPE_READ_ONLY) e prossima riga
    int         cur_pos;
    DbPrepared* prep;           // albero analizzato una volta (P2.2), al primo EXECUTE; NULL = col testo
    bool        prep_tried;
} MyStmt;

typedef struct { MyStmt* v; int n, cap; uint32_t next_id; bool autocommit; } MyStmts;   // + autocommit della connessione

#define MAX_STMTS 4096           // come max_prepared_stmt_count, ma per connessione

static void stmt_clear_ld(MyStmt* st) {
    for (int i = 0; st->ld && i < st->nparams; i++) { free(st->ld[i].p); st->ld[i] = (MwLongData){0}; }
    st->ld_total = 0;
    st->ld_too_long = false;
}

static void stmt_close_cursor(MyStmt* st) {
    db_result_free(st->cur);
    st->cur = NULL;
    st->cur_pos = 0;
}

static void stmt_free(MyStmt* st) {
    db_prepared_free(st->prep);
    st->prep = NULL;
    stmt_close_cursor(st);
    stmt_clear_ld(st);
    free(st->ld);
    free(st->types);
    free(st->sql);
}

static MyStmt* stmt_find(MyStmts* ss, uint32_t id) {
    for (int i = 0; i < ss->n; i++) if (ss->v[i].id == id) return &ss->v[i];
    return NULL;
}

static void stmt_close(MyStmts* ss, uint32_t id) {
    MyStmt* st = stmt_find(ss, id);
    if (!st) return;
    stmt_free(st);
    *st = ss->v[--ss->n];
}

static void stmts_free(MyStmts* ss) {
    for (int i = 0; i < ss->n; i++) stmt_free(&ss->v[i]);
    free(ss->v);
    *ss = (MyStmts){0};
}

static bool has_word(const char* s, const char* w) {
    size_t l = strlen(w);
    for (const char* p = s; *p; p++)
        if (!strncasecmp(p, w, l) && (p == s || (!isalnum((unsigned char)p[-1]) && p[-1] != '_')) &&
            !isalnum((unsigned char)p[l]) && p[l] != '_') return true;
    return false;
}

// istruzione che legge soltanto: per conoscere le colonne la si può eseguire già al PREPARE
static bool stmt_reads_only(const char* sql) {
    while (isspace((unsigned char)*sql) || *sql == '(') sql++;
    static const char* const W[] = { "SELECT", "WITH", "SHOW", "DESCRIBE", "DESC", "EXPLAIN", "VALUES", "TABLE" };
    for (size_t i = 0; i < sizeof(W) / sizeof(W[0]); i++) {
        size_t l = strlen(W[i]);
        if (!strncasecmp(sql, W[i], l) && !isalnum((unsigned char)sql[l]) && sql[l] != '_') {
            if (i == 1) return !has_word(sql, "INSERT") && !has_word(sql, "UPDATE") && !has_word(sql, "DELETE");
            return true;
        }
    }
    return false;
}

// COM_STMT_PREPARE: si contano i '?'; per una lettura si esegue l'istruzione con i parametri a NULL
// così il client conosce subito le colonne (mysqli_stmt_result_metadata, JDBC getMetaData)
static void my_prepare(MyStmts* ss, MwOut* o, const char* sql) {
    if (ss->n >= MAX_STMTS) { mw_err(o, 1461, "42000", "Too many prepared statements on this connection (max 4096): close the ones you do not need"); return; }
    const char* q = sql;
    while (isspace((unsigned char)*q)) q++;
    if (!*q) { mw_err(o, 1065, "42000", "Query was empty"); return; }
    int np = mw_count_params(sql);
    if (np > 65535) { mw_err(o, 1390, "HY000", "Prepared statement contains too many placeholders"); return; }
    if (ss->n == ss->cap) {
        int nc = ss->cap ? ss->cap * 2 : 8;
        MyStmt* nv = realloc(ss->v, sizeof(MyStmt) * (size_t)nc);
        if (!nv) { mw_err(o, 1105, "HY000", "out of memory"); return; }
        ss->v = nv;
        ss->cap = nc;
    }
    MyStmt st = { .id = ++ss->next_id, .sql = strdup(sql), .nparams = np };
    st.types = calloc((size_t)(np ? np : 1), 2);
    st.ld = calloc((size_t)(np ? np : 1), sizeof(MwLongData));
    if (!st.sql || !st.types || !st.ld) { stmt_free(&st); mw_err(o, 1105, "HY000", "out of memory"); return; }
    QueryResult* meta = NULL;
    if (stmt_reads_only(sql)) {
        // i '?' come NULL: stessa forma del risultato, quasi sempre senza righe da leggere
        // solo la descrizione: prima la SELECT veniva eseguita (due volte per ogni EXECUTE, e NEXTVAL, le
        // funzioni dell'utente e FOR UPDATE avevano effetto già al PREPARE)
        char* text = mw_with_nulls(sql);
        if (text && !mw_client_noise(&(MwOut){0}, text, 0)) meta = db_describe(text);
        free(text);
        if (meta && !meta->success) {                      // errore vero (tabella o colonna sbagliata): come MySQL
            my_error(o, meta->error);
            db_result_free(meta);
            stmt_free(&st);
            return;
        }
    }
    ss->v[ss->n++] = st;
    const char* cur = db_current_database();
    mw_prepare_ok(o, st.id, np, meta, cur ? cur : "", my_status(ss->autocommit));
    db_result_free(meta);
}

// (fuori dal motore: una SELECT senza cursore fuori da una transazione va in parallelo, P1.17; il resto entra nel
// motore qui, dopo il bind dei parametri, che si fa una volta sola: consuma i dati di COM_STMT_SEND_LONG_DATA)
static bool my_enter(SvServer* s, DbSession* ds);
static void my_leave(SvServer* s, DbSession* ds);
static void my_execute(SvServer* s, Conn* c, MyStmts* ss, MwOut* o, const uint8_t* p, size_t n, const char* user, DbSession* ds) {
    if (n < 5) { mw_err(o, 1835, "HY000", "Malformed COM_STMT_EXECUTE packet"); return; }
    uint32_t id = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    MyStmt* st = stmt_find(ss, id);
    if (!st) { mw_err(o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_execute"); return; }
    if (st->ld_too_long) {                                 // dati lunghi oltre il limite: buttati, come max_allowed_packet
        stmt_clear_ld(st);
        mw_err(o, 1153, "08S01", "Got a packet bigger than 'max_allowed_packet' bytes (COM_STMT_SEND_LONG_DATA)");
        return;
    }
    char err[160];
    char** lits = NULL;
    char* sql = mw_bind_execute(st->sql, p + 5, n - 5, st->nparams, st->types, &st->types_set, st->ld, &lits, err, sizeof(err));
    stmt_clear_ld(st);                                     // i dati lunghi valgono per un solo EXECUTE
    if (!sql) { mw_err(o, 1210, "HY000", err); return; }
    stmt_close_cursor(st);                                 // un nuovo EXECUTE chiude il cursore precedente
    if (!st->prep_tried) { st->prep = db_prepared_new(st->sql); st->prep_tried = true; }   // al primo EXECUTE
    bool want_cursor = (p[5] & 0x07) != 0;                 // CURSOR_TYPE_READ_ONLY / FOR_UPDATE / SCROLLABLE
    if (want_cursor || !my_query_ro(s, c, o, sql, user, ds, ss->autocommit, true, st->prep, lits, st->nparams)) {
        if (!my_enter(s, ds)) mw_err(o, 1205, "HY000", "Lock wait timeout exceeded: another session has an open transaction");
        else {
            if (!db_set_user(user)) mw_err(o, 1045, "28000", "The user no longer exists");
            else my_query_ex(s, c, o, sql, user, true, &ss->autocommit, want_cursor ? &st->cur : NULL, st->prep, lits, st->nparams);
            db_set_user(NULL);
            my_leave(s, ds);
        }
    }
    for (int i = 0; lits && i < st->nparams; i++) free(lits[i]);
    free(lits);
    free(sql);
}

// COM_STMT_SEND_LONG_DATA: stmt id, numero del parametro, un pezzo del valore (nessuna risposta)
static void my_long_data(MyStmts* ss, const uint8_t* p, size_t n, size_t max) {
    if (n < 7) return;
    uint32_t id = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    unsigned k = (unsigned)p[5] | (unsigned)p[6] << 8;
    MyStmt* st = stmt_find(ss, id);
    if (!st || (int)k >= st->nparams) return;
    MwLongData* d = &st->ld[k];
    size_t add = n - 7;
    // tetto per statement (CR-M3): prima i pezzi si accumulavano senza limite fino all'EXECUTE
    if (st->ld_too_long || st->ld_total + add > max) {
        if (!st->ld_too_long) for (int i = 0; i < st->nparams; i++) { free(st->ld[i].p); st->ld[i] = (MwLongData){0}; }
        st->ld_too_long = true;
        return;
    }
    st->ld_total += add;
    char* q = realloc(d->p, d->n + add + 1);
    if (!q) return;
    memcpy(q + d->n, p + 7, add);
    d->p = q;
    d->n += add;
    d->p[d->n] = '\0';
    d->set = true;
}

static void serve_mysql(Conn* c) {
    db_set_mysql_mode(true);                     // questo thread serve solo la connessione MySQL
    db_set_lock_wait_hooks(lock_wait_leave, lock_wait_enter, c->s);
    SvServer* s = c->s;
    InBuf in = {0};
    MwOut o = {0};
    set_timeout(c->fd, 8 * 3600 * 1000);                 // wait_timeout di MySQL: 8 ore
    uint8_t scramble[20];
    char tok[48];
    if (!sv_random_token(tok, 20)) return;
    for (int i = 0; i < 20; i++) scramble[i] = (uint8_t)((tok[i] % 94) + 33);   // byte stampabili, mai 0
    mx_lock(&s->conn_mx);
    uint32_t id = ++s->mysql_ids;
    mx_unlock(&s->conn_mx);
    mw_handshake(&o, id, scramble, s->tls != NULL);
    if (!my_send(c, &o)) { free(o.p); return; }

    MyPkt pk;
    if (!my_read(s, c, &in, &pk, 65536)) { free(o.p); free(in.data); return; }
    // richiesta SSL (32 byte con CLIENT_SSL): handshake TLS, poi il login arriva cifrato
    if (s->tls && pk.n == 32 && (((uint32_t)pk.p[0] | (uint32_t)pk.p[1] << 8 | (uint32_t)pk.p[2] << 16 | (uint32_t)pk.p[3] << 24) & MW_CLIENT_SSL)) {
        free(pk.p);
        c->mytls = tls_accept(s->tls, c->fd);
        if (!c->mytls) { free(o.p); free(in.data); return; }
        if (!my_read(s, c, &in, &pk, 65536)) { tls_close(c->mytls); c->mytls = NULL; free(o.p); free(in.data); return; }
    }
    MwLogin lg;
    bool parsed = mw_parse_login(pk.p, pk.n, &lg);
    o.seq = (uint8_t)(pk.seq + 1);
    free(pk.p);
    if (!parsed) { mw_err(&o, 1043, "08S01", "Bad handshake (protocol 4.1 required)"); my_send(c, &o); free(o.p); free(in.data); return; }
    char user[64], why[300];
    double lwait = login_blocked(s, lg.user, c->client);
    int lr = -1;
    if (lwait > 0) snprintf(why, sizeof(why), "Too many wrong passwords for user '%.63s': try again in %.0f s", lg.user, lwait / 1000.0 + 0.999);
    else lr = my_login(s, c, &in, &o, &lg, scramble, user, sizeof(user), why, sizeof(why));
    if (lr != 1) {
        char m[400];
        if (lr == -1 && why[0]) snprintf(m, sizeof(m), "%s", why);
        else snprintf(m, sizeof(m), "Access denied for user '%.63s' (using password: %s)", lg.user, lg.auth_len ? "YES" : "NO");
        if (lwait <= 0) { login_failed(s, lg.user, c->client); sleep_ms(300); }   // rallenta i tentativi
        mw_err(&o, 1045, "28000", m);
        my_send(c, &o);
        if (!s->cfg.quiet) fprintf(stderr, "%s mysql login refused for '%s'\n", c->client, lg.user);
        free(o.p); free(in.data);
        return;
    }
    login_succeeded(s, lg.user, c->client);
    DbSession* ds = db_session_new();                      // P1.17: il login non aspetta il motore
    if (!ds) { mw_err(&o, 1040, "08004", "Too many connections"); my_send(c, &o); free(o.p); free(in.data); return; }
    const char* first_db = lg.db[0] ? lg.db : s->default_db;
    bool ok = true;
    if (first_db && first_db[0]) {
        char uerr[300];
        if (!sv_name_ok(first_db) || strlen(first_db) >= SV_MAX_NAME_LEN) { my_error(&o, "Unknown database (invalid name)"); ok = false; }
        else if (!db_session_use(ds, first_db, user, uerr, sizeof(uerr))) { my_error(&o, uerr); ok = false; }
    }
    MyStmts stmts = { .autocommit = true };
    if (s->procs) {                                        // voce di SHOW PROCESSLIST, flag di KILL QUERY
        mx_lock(&s->conn_mx);
        MyProc* pr = &s->procs[c->slot];
        memset(pr->user, 0, sizeof(pr->user));
        pr->used = true; pr->busy = false; pr->kill_conn = false;
        pr->id = id;
        snprintf(pr->user, sizeof(pr->user), "%s", user);
        snprintf(pr->host, sizeof(pr->host), "%s:%d", c->client, c->client_port);
        pr->since = now_ms();
        pr->info[0] = pr->db[0] = '\0';
        atomic_store(&pr->cancel, 0);
        mx_unlock(&s->conn_mx);
        db_set_thread_cancel(&pr->cancel);
    }
    if (ok) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
    else if (!o.n) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded");
    if (!my_send(c, &o) || !ok) goto done;
    if (!s->cfg.quiet) fprintf(stderr, "%s mysql login '%s'\n", c->client, user[0] ? user : "root");

    size_t max = s->cfg.max_body ? s->cfg.max_body : (16u << 20);
    while (!s->stop && my_read(s, c, &in, &pk, max)) {
        o.seq = (uint8_t)(pk.seq + 1);
        uint8_t cmd = pk.n ? pk.p[0] : 0;
        if (cmd == MW_COM_QUIT) { free(pk.p); break; }
        if (cmd == MW_COM_PING) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
        else if (cmd == MW_COM_FIELD_LIST) mw_eof(&o, MW_STATUS_AUTOCOMMIT);
        else if (cmd == MW_COM_STMT_CLOSE) {               // nessuna risposta
            if (pk.n >= 5) stmt_close(&stmts, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24);
        } else if (cmd == MW_COM_STMT_SEND_LONG_DATA) my_long_data(&stmts, pk.p, pk.n, max);   // nessuna risposta
        else if (cmd == MW_COM_STMT_RESET) {
            MyStmt* st = pk.n >= 5 ? stmt_find(&stmts, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24) : NULL;
            if (!st) mw_err(&o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_reset");
            else { stmt_clear_ld(st); stmt_close_cursor(st); mw_ok(&o, 0, 0, my_status(stmts.autocommit), NULL); }
        } else if (cmd == MW_COM_STMT_FETCH) {                 // righe dal cursore (già calcolate): niente motore
            uint32_t sid = pk.n >= 9 ? (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24 : 0;
            uint32_t cnt = pk.n >= 9 ? (uint32_t)pk.p[5] | (uint32_t)pk.p[6] << 8 | (uint32_t)pk.p[7] << 16 | (uint32_t)pk.p[8] << 24 : 0;
            MyStmt* st = sid ? stmt_find(&stmts, sid) : NULL;
            char em[96];
            snprintf(em, sizeof(em), "The statement (%u) has no open cursor.", (unsigned)sid);
            if (!st) mw_err(&o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_fetch");
            else if (!st->cur) mw_err(&o, 1421, "HY000", em);
            else mw_cursor_fetch(&o, st->cur, &st->cur_pos, cnt ? cnt : 1, my_status(stmts.autocommit));
        } else if (cmd == MW_COM_STATISTICS) {              // una riga di testo, come mysqladmin status
            SvStats stt;
            sv_server_stats(s, &stt);
            char line[200];
            int ll = snprintf(line, sizeof(line), "Uptime: %.0f  Threads: %d  Questions: %lld  Slow queries: 0  Opens: 0  Open tables: 0",
                              stt.uptime_s, stt.connections, stt.requests);
            mw_begin(&o);
            mw_bytes(&o, line, (size_t)ll);
            mw_end(&o);
        } else if (cmd == MW_COM_SET_OPTION) {              // multi-statements on / off: sempre ammessi
            mw_eof(&o, my_status(stmts.autocommit));
        } else if (cmd == MW_COM_CHANGE_USER) {             // nuovo utente sulla stessa connessione (pool di JDBC)
            size_t pos = 1;
            MwLogin nl;
            memset(&nl, 0, sizeof(nl));
            while (pos < pk.n && pk.p[pos] && pos - 1 < sizeof(nl.user) - 1) { nl.user[pos - 1] = (char)pk.p[pos]; pos++; }
            while (pos < pk.n && pk.p[pos]) pos++;
            pos++;
            size_t al = pos < pk.n ? pk.p[pos++] : 0;
            if (pos + al > pk.n) al = 0;
            if (al > sizeof(nl.auth)) al = sizeof(nl.auth);
            memcpy(nl.auth, pk.p + pos, al);
            nl.auth_len = al;
            pos += al;
            size_t dk = 0;
            while (pos < pk.n && pk.p[pos] && dk < sizeof(nl.db) - 1) nl.db[dk++] = (char)pk.p[pos++];
            while (pos < pk.n && pk.p[pos]) pos++;
            pos++;
            pos += 2;                                      // set di caratteri
            size_t pk2 = 0;                                // plugin di autenticazione (se il client lo manda)
            while (pos < pk.n && pk.p[pos] && pk2 < sizeof(nl.plugin) - 1) nl.plugin[pk2++] = (char)pk.p[pos++];
            char nu[64], why2[300];
            double w2 = login_blocked(s, nl.user, c->client);
            int lr2 = w2 > 0 ? -1 : my_login(s, c, &in, &o, &nl, scramble, nu, sizeof(nu), why2, sizeof(why2));
            if (lr2 != 1) {
                if (w2 <= 0) login_failed(s, nl.user, c->client);
                mw_err(&o, 1045, "28000", "Access denied for the new user");
                my_send(c, &o);
                free(pk.p);
                break;                                     // come MySQL: la connessione si chiude
            }
            bool chg_ok = true;
            if (!my_enter(s, ds)) chg_ok = false;
            else {
                if (db_session_in_transaction(ds)) db_rollback();   // lo stato della sessione riparte da capo
                stmts_free(&stmts);
                stmts.autocommit = true;
                if (nl.db[0]) {
                    db_set_user(nu);
                    QueryResult* r = my_use_db(nl.db);
                    if (!r || !r->success) { my_error(&o, r ? r->error : "out of memory"); chg_ok = false; }
                    db_result_free(r);
                    db_set_user(NULL);
                }
                my_leave(s, ds);
            }
            if (chg_ok) {
                snprintf(user, sizeof(user), "%s", nu);
                if (s->procs) { mx_lock(&s->conn_mx); snprintf(s->procs[c->slot].user, sizeof(s->procs[c->slot].user), "%s", nu); mx_unlock(&s->conn_mx); }
                mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
            } else if (!o.n) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded");
        } else if (cmd == MW_COM_PROCESS_KILL && pk.n >= 5) {     // COM_PROCESS_KILL id: come KILL CONNECTION id
            my_kill(s, c, &o, user, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24, false);
        } else if (cmd == MW_COM_QUERY && pk.n >= 1 && (pk.p[pk.n] = 0, my_admin_cmd(s, c, &o, (char*)pk.p + 1, user))) {
            // KILL / SHOW PROCESSLIST: risposta già in o (senza entrare nel motore)
        } else if (cmd == MW_COM_QUERY || cmd == MW_COM_INIT_DB || cmd == MW_COM_RESET_CONNECTION ||
                   cmd == MW_COM_STMT_PREPARE || cmd == MW_COM_STMT_EXECUTE) {
            proc_begin(s, c, ds, cmd == MW_COM_QUERY ? (pk.p[pk.n] = 0, (char*)pk.p + 1) : cmd == MW_COM_STMT_EXECUTE ? "(prepared statement)" : "");
            char uerr[300];
            if (cmd == MW_COM_QUERY && (pk.p[pk.n] = 0, my_query_ro(s, c, &o, (char*)pk.p + 1, user, ds, stmts.autocommit, false, NULL, NULL, 0))) {
                // letta in parallelo (P1.17)
            } else if (cmd == MW_COM_STMT_EXECUTE) {          // entra nel motore da sé, se serve (P1.17)
                my_execute(s, c, &stmts, &o, pk.p, pk.n, user, ds);
            } else if (cmd == MW_COM_INIT_DB) {               // USE senza il motore in esclusiva (P1.17)
                pk.p[pk.n] = 0;
                const char* nm = (const char*)pk.p + 1;
                if (sv_name_ok(nm) && strlen(nm) < SV_MAX_NAME_LEN && db_session_use(ds, nm, user, uerr, sizeof(uerr)))
                    mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                else my_error(&o, sv_name_ok(nm) && strlen(nm) < SV_MAX_NAME_LEN ? uerr : "Unknown database (invalid name)");
            } else if (!my_enter(s, ds)) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded: another session has an open transaction");
            else {
                if (!db_set_user(user)) mw_err(&o, 1045, "28000", "The user no longer exists");
                else if (cmd == MW_COM_QUERY) {
                    char* sql = (char*)pk.p + 1;
                    pk.p[pk.n] = 0;
                    my_query(s, c, &o, sql, user, false, &stmts.autocommit);
                } else if (cmd == MW_COM_STMT_PREPARE) {
                    pk.p[pk.n] = 0;
                    my_prepare(&stmts, &o, (char*)pk.p + 1);
                } else if (cmd == MW_COM_INIT_DB) {
                    QueryResult* r = my_use_db((char*)pk.p + 1);
                    if (r && r->success) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                    else my_error(&o, r ? r->error : "out of memory");
                    db_result_free(r);
                } else {                                   // COM_RESET_CONNECTION: transazione annullata
                    if (in_transaction()) db_rollback();
                    stmts_free(&stmts);
                    stmts.autocommit = true;
                    mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                }
                db_set_user(NULL);
                my_leave(s, ds);
            }
            proc_end(s, c);
        } else mw_err(&o, 1047, "08S01", "Unknown command");
        free(pk.p);
        if (o.n && !my_send(c, &o)) break;
        // transazione aperta: la connessione muta per MYSQL_TX_IDLE_MS si chiude e la transazione si annulla
        set_timeout(c->fd, db_session_in_transaction(ds) ? MYSQL_TX_IDLE_MS : 8 * 3600 * 1000);
    }
done:
    if (s->procs) { mx_lock(&s->conn_mx); s->procs[c->slot].used = false; mx_unlock(&s->conn_mx); db_set_thread_cancel(NULL); }
    stmts_free(&stmts);
    mx_lock(&s->exec_mx);
    db_session_end(ds);                                    // una transazione lasciata aperta viene annullata
    mx_unlock(&s->exec_mx);
    free(o.p);
    free(in.data);
}

// ── thread, accettazione ────────────────────────────────────────

static void conn_finish(Conn* c) {
    SvServer* s = c->s;
    if (c->mytls) tls_close(c->mytls);
    mx_lock(&s->conn_mx);
    if (c->slot >= 0) s->conns[c->slot] = BAD_SOCK;   // -1: connessione interna in memoria (nessuno slot)
    s->active--;
    mx_unlock(&s->conn_mx);
    sock_close(c->fd);
    free(c);
}

// stack dei thread che eseguono SQL: 8 MB riservati (solo memoria virtuale). Il default di Windows (quello
// dell'eseguibile, 1-2 MB) non basta per le viste annidate al limite (16) o per procedure / trigger annidati: con
// 1 MB una catena di viste faceva cadere il server (P3.9). Su Linux il default dipende da ulimit -s
#define SV_THREAD_STACK ((size_t)8 << 20)

#ifdef _WIN32
static DWORD WINAPI conn_thread(LPVOID arg) { Conn* c = (Conn*)arg; if (c->tls) tls_serve(c->s->tls, c->fd, c->client, c->client_port, c->s->port, c->s->tls_secret, &c->s->stop); else if (c->smtp) mail_smtp_serve(c->s->mail, c->fd, c->client, &c->s->stop); else if (c->redis) resp_serve(c->s->redis, c->fd, &c->s->stop); else if (c->mysql) serve_mysql(c); else serve_connection(c); conn_finish(c); return 0; }
static bool spawn(Conn* c) {
    HANDLE h = CreateThread(NULL, SV_THREAD_STACK, conn_thread, c, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) return false;
    CloseHandle(h);
    return true;
}
#else
static void* conn_thread(void* arg) { Conn* c = (Conn*)arg; if (c->tls) tls_serve(c->s->tls, c->fd, c->client, c->client_port, c->s->port, c->s->tls_secret, &c->s->stop); else if (c->smtp) mail_smtp_serve(c->s->mail, c->fd, c->client, &c->s->stop); else if (c->redis) resp_serve(c->s->redis, c->fd, &c->s->stop); else if (c->mysql) serve_mysql(c); else serve_connection(c); conn_finish(c); return NULL; }
static bool spawn(Conn* c) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, SV_THREAD_STACK);
    bool ok = pthread_create(&t, &a, conn_thread, c) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
#endif

// ── connessioni interne in memoria (P2.5) ──
// Il ponte TLS e ogni stream HTTP/2 parlano al server HTTP con un socketpair invece di una connessione TCP
// a 127.0.0.1: niente accept né slot di connessione. Il ponte TLS HTTP/1.1 (una connessione lunga) ha il suo
// thread come prima; gli stream HTTP/2 (una richiesta ciascuno, "Connection: close") vanno in coda a un pool
// fisso di INNER_WORKERS thread, così 50 connessioni HTTP/2 con 32 stream ciascuna non diventano 1600 thread.
// Coda piena: lo stream riceve 503. Windows non ha socketpair: resta la connessione TCP locale.
#ifndef _WIN32
#define INNER_WORKERS 24
#define INNER_QUEUE   8192
typedef struct InnerPool {
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    Conn*           q[INNER_QUEUE];
    int             head, n;
    pthread_t       th[INNER_WORKERS];
    int             nth;
    bool            stop;
} InnerPool;

static void* inner_worker(void* arg) {
    SvServer* s = arg;
    InnerPool* p = s->inner;
    for (;;) {
        pthread_mutex_lock(&p->mx);
        while (!p->n && !p->stop) pthread_cond_wait(&p->cv, &p->mx);
        if (!p->n) { pthread_mutex_unlock(&p->mx); break; }     // stop e coda vuota
        Conn* c = p->q[p->head];
        p->head = (p->head + 1) % INNER_QUEUE;
        p->n--;
        pthread_mutex_unlock(&p->mx);
        serve_connection(c);
        conn_finish(c);
    }
    return NULL;
}

static bool inner_enqueue(SvServer* s, Conn* c) {
    if (!s->inner) {                                   // primo stream: si avvia il pool (con conn_mx)
        mx_lock(&s->conn_mx);
        if (!s->inner) {
            InnerPool* p = calloc(1, sizeof(InnerPool));
            if (p) {
                pthread_mutex_init(&p->mx, NULL);
                pthread_cond_init(&p->cv, NULL);
                s->inner = p;
                pthread_attr_t ta;
                pthread_attr_init(&ta);
                pthread_attr_setstacksize(&ta, SV_THREAD_STACK);
                for (int i = 0; i < INNER_WORKERS; i++)
                    if (pthread_create(&p->th[p->nth], &ta, inner_worker, s) == 0) p->nth++;
                pthread_attr_destroy(&ta);
            }
        }
        mx_unlock(&s->conn_mx);
        if (!s->inner || !s->inner->nth) return false;
    }
    InnerPool* p = s->inner;
    pthread_mutex_lock(&p->mx);
    bool ok = !p->stop && p->n < INNER_QUEUE;
    if (ok) {
        p->q[(p->head + p->n) % INNER_QUEUE] = c;
        p->n++;
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&p->mx);
    return ok;
}

static void inner_pool_stop(SvServer* s) {
    InnerPool* p = s->inner;
    if (!p) return;
    pthread_mutex_lock(&p->mx);
    p->stop = true;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mx);
    for (int i = 0; i < p->nth; i++) pthread_join(p->th[i], NULL);
    pthread_mutex_destroy(&p->mx);
    pthread_cond_destroy(&p->cv);
    free(p);
    s->inner = NULL;
}

static sock_t inner_connect(void* ud, bool one_request) {
    SvServer* s = ud;
    if (s->stop) return BAD_SOCK;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return BAD_SOCK;
    Conn* c = calloc(1, sizeof(Conn));
    if (!c) { close(sv[0]); close(sv[1]); return BAD_SOCK; }
    c->s = s;
    c->fd = sv[1];
    c->slot = -1;
    snprintf(c->client, sizeof(c->client), "127.0.0.1");   // il vero indirizzo arriva con la riga SVTLS
    mx_lock(&s->conn_mx);
    s->active++;
    mx_unlock(&s->conn_mx);
    bool ok = one_request ? inner_enqueue(s, c) : spawn(c);
    if (!ok) {
        mx_lock(&s->conn_mx);
        s->active--;
        mx_unlock(&s->conn_mx);
        close(sv[0]);
        close(sv[1]);
        free(c);
        return BAD_SOCK;
    }
    return sv[0];
}
#endif

// thread del processo (diagnostica: /api/v1/metrics, test del carico HTTP/2); -1 se non si sa
int sv_process_threads(void) {
#ifdef __linux__
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int n = -1;
    while (fgets(line, sizeof(line), f)) if (!strncmp(line, "Threads:", 8)) { n = atoi(line + 8); break; }
    fclose(f);
    return n;
#else
    return -1;
#endif
}

// socket in ascolto su addr:port (port 0 = scelta dal sistema, *actual = quella vera)
static sock_t listen_tcp(const char* addr_s, int port, int* actual) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr(addr_s);
    sock_t fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == BAD_SOCK) return BAD_SOCK;
    int one = 1;
#ifndef _WIN32
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#else
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
#endif
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) { sock_close(fd); return BAD_SOCK; }
    socklen_t al = sizeof(addr);
    getsockname(fd, (struct sockaddr*)&addr, &al);
    *actual = ntohs(addr.sin_port);
    return fd;
}

// ── porte occupate ──────────────────────────────────────────────

// P4.22: la porta di cui parla un errore di avvio ("port 3306 (MySQL) is in use by ...", "cannot listen on
// 127.0.0.1:8484 ..."), 0 se non è un errore di porta
int sv_busy_port(const char* err) {
    if (!err) return 0;
    const char* p = strstr(err, "port ");
    if (p && strstr(err, "is in use")) return atoi(p + 5);
    p = strstr(err, "cannot listen on ");
    if (p && (p = strchr(p + 17, ':'))) return atoi(p + 1);
    return 0;
}

int sv_next_free_port(const char* bind_addr, int from) {
    const char* a = bind_addr && bind_addr[0] ? bind_addr : "127.0.0.1";
    for (int port = from + 1; port <= 65535 && port <= from + 200; port++) {
        int got;
        sock_t fd = listen_tcp(a, port, &got);
        if (fd == BAD_SOCK) continue;
        sock_close(fd);
        return port;
    }
    return 0;
}

bool sv_port_owner(int port, char* out, size_t outsz) {
    out[0] = '\0';
#ifdef _WIN32
    ULONG sz = 0;
    GetExtendedTcpTable(NULL, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    MIB_TCPTABLE_OWNER_PID* t = sz ? malloc(sz) : NULL;
    bool found = false;
    if (t && GetExtendedTcpTable(t, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
        for (DWORD i = 0; i < t->dwNumEntries && !found; i++) {
            if (ntohs((u_short)t->table[i].dwLocalPort) != port) continue;
            DWORD pid = t->table[i].dwOwningPid;
            char name[MAX_PATH] = "";
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) {
                DWORD nl = sizeof(name);
                if (!QueryFullProcessImageNameA(h, 0, name, &nl)) name[0] = '\0';
                CloseHandle(h);
            }
            const char* b = strrchr(name, '\\');
            snprintf(out, outsz, "%s (pid %lu)", name[0] ? (b ? b + 1 : name) : "another program", (unsigned long)pid);
            found = true;
        }
    }
    free(t);
    return found;
#else
    // /proc/net/tcp[6]: la riga in ascolto (stato 0A) sulla porta -> inode del socket -> processo con quel socket
    unsigned long inode = 0;
    unsigned uid = 0;
    static const char* const F[] = { "/proc/net/tcp", "/proc/net/tcp6" };
    for (int k = 0; k < 2 && !inode; k++) {
        FILE* f = fopen(F[k], "r" SV_FE);
        if (!f) continue;
        char line[512];
        if (!fgets(line, sizeof(line), f)) { fclose(f); continue; }
        while (fgets(line, sizeof(line), f)) {
            char local[64], rem[64];
            unsigned st, u;
            unsigned long ino;
            if (sscanf(line, "%*d: %63s %63s %x %*s %*s %*s %u %*d %lu", local, rem, &st, &u, &ino) != 5) continue;
            char* colon = strrchr(local, ':');
            if (st != 0x0A || !colon || (int)strtol(colon + 1, NULL, 16) != port) continue;
            inode = ino;
            uid = u;
            break;
        }
        fclose(f);
    }
    if (!inode) return false;
    char want[64];
    snprintf(want, sizeof(want), "socket:[%lu]", inode);
    DIR* d = opendir("/proc");
    struct dirent* e;
    while (d && (e = readdir(d)) && !out[0]) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char fdp[300];
        snprintf(fdp, sizeof(fdp), "/proc/%s/fd", e->d_name);
        DIR* fd = opendir(fdp);
        struct dirent* x;
        while (fd && (x = readdir(fd))) {
            char lp[600], tgt[128];
            snprintf(lp, sizeof(lp), "%s/%s", fdp, x->d_name);
            ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
            if (n <= 0) continue;
            tgt[n] = '\0';
            if (strcmp(tgt, want)) continue;
            char cp[300], comm[64] = "";
            snprintf(cp, sizeof(cp), "/proc/%s/comm", e->d_name);
            FILE* c = fopen(cp, "r" SV_FE);
            if (c) { if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = '\0'; fclose(c); }
            snprintf(out, outsz, "%s (pid %s)", comm[0] ? comm : "a program", e->d_name);
            break;
        }
        if (fd) closedir(fd);
    }
    if (d) closedir(d);
    // processo di un altro utente (es. il servizio mysqld del sistema): almeno il suo utente
    if (!out[0]) snprintf(out, outsz, "a program of user %u%s", uid, uid == 0 ? " (root: a system service)" : "");
    return true;
#endif
}

static bool port_free(const char* addr_s, int port) {
    int actual;
    sock_t fd = listen_tcp(addr_s, port, &actual);
    if (fd == BAD_SOCK) return false;
    sock_close(fd);
    return true;
}

int sv_ports_check(const SvServerConfig* cfg, char* msg, size_t msgsz) {
    const char* addr = cfg->bind_addr ? cfg->bind_addr : "127.0.0.1";
    struct { bool on; int port; const char* what; const char* hint; } P[] = {
        { true, cfg->port, "web", "another web server (Apache, nginx, XAMPP)?" },
        { cfg->mysql, cfg->mysql_port, "MySQL", "MySQL / MariaDB / XAMPP already running?" },
        { cfg->mail, cfg->mail_port, "mail catcher", "Mailpit / MailHog already running?" },
        { cfg->https, cfg->https_port, "HTTPS", "another web server?" },
    };
    int busy = 0;
    size_t k = 0;
    msg[0] = '\0';
    for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
        if (!P[i].on || P[i].port <= 0 || port_free(addr, P[i].port)) continue;
        char who[160];
        bool known = sv_port_owner(P[i].port, who, sizeof(who));
        if (k < msgsz)
            k += (size_t)snprintf(msg + k, msgsz - k, "%sport %d (%s) is in use%s%s%s", busy ? "; " : "", P[i].port, P[i].what,
                                  known ? " by " : " - ", known ? who : P[i].hint, "");
        busy++;
    }
    return busy;
}

// percorso di questo eseguibile (per sendmail_path di PHP)
static bool __attribute__((unused)) self_exe(char* out, size_t n) {
#ifdef _WIN32
    DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
    return k > 0 && k < n;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    if (k <= 0) return false;
    out[k] = '\0';
    return true;
#endif
}


// ── servizi: avvio e arresto uno per uno ────────────────────────

enum { CK_HTTP = 0, CK_MYSQL = 1, CK_SMTP = 2, CK_TLS = 3, CK_REDIS = 4 };
#define MAX_REDIS_CONNS 64           // P4.11: client Redis insieme (worker, sessioni, cache)

// uno slot libero di conns[] per una connessione di quel tipo, entro il suo budget (P2.16: HTTP + HTTPS max_clients,
// MySQL max_mysql, SMTP max_smtp) e il limite per indirizzo; -1 = nessuno. Con il budget HTTP pieno si chiude la
// connessione keep-alive inattiva da più tempo (come fanno nginx e Apache: il browser la riapre da solo) e si
// aspetta che il suo thread liberi il posto. Lo chiama solo il ciclo di accept: uno slot trovato libero resta libero
static int take_slot(SvServer* s, int kind, uint64_t akey) {
    bool web = kind == CK_HTTP || kind == CK_TLS;
    int budget = kind == CK_MYSQL ? s->cfg.max_mysql : kind == CK_SMTP ? s->cfg.max_smtp : kind == CK_REDIS ? MAX_REDIS_CONNS : s->cfg.max_clients;
    int per_addr = s->cfg.max_per_addr > 0 ? s->cfg.max_per_addr : MAX_PER_ADDR;
    for (int round = 0; round < 2; round++) {
        mx_lock(&s->conn_mx);
        int slot = -1, same = 0, used = 0, victim = -1;
        long long oldest = 0;
        for (int i = 0; i < s->nslots; i++) {
            if (s->conns[i] == BAD_SOCK) { if (slot < 0) slot = i; continue; }
            if (akey && s->conn_addr && s->conn_addr[i] == akey) same++;
            int k = s->conn_kind[i];
            if (k == kind || (web && (k == CK_HTTP || k == CK_TLS))) used++;
            long long t = atomic_load(&s->conn_idle[i]);
            if (k == CK_HTTP && t > 0 && (victim < 0 || t < oldest)) { victim = i; oldest = t; }
        }
        if (akey && same >= per_addr) { mx_unlock(&s->conn_mx); return -1; }
        if (used < budget && slot >= 0) { mx_unlock(&s->conn_mx); return slot; }
        if (round == 1 || !web || victim < 0) { mx_unlock(&s->conn_mx); return -1; }
        // -1 = scelta: se intanto è arrivata una richiesta (il thread ha già rimesso 0) non la si tocca
        if (!atomic_compare_exchange_strong(&s->conn_idle[victim], &oldest, -1)) { mx_unlock(&s->conn_mx); continue; }
        shutdown(s->conns[victim], 2);              // il thread della connessione esce e libera lo slot
        mx_unlock(&s->conn_mx);
        for (double t0 = now_ms(); now_ms() - t0 < 500;) {
            mx_lock(&s->conn_mx);
            bool freed = s->conns[victim] == BAD_SOCK;
            mx_unlock(&s->conn_mx);
            if (freed) break;
            sleep_ms(1);
        }
    }
    return -1;
}

static void svc_port_error(SvServer* s, int port, const char* what, char* err, size_t errsz) {
    char who[160];
    if (sv_port_owner(port, who, sizeof(who))) snprintf(err, errsz, "port %d (%s) is in use by %s", port, what, who);
    else snprintf(err, errsz, "cannot listen on %s:%d for %s (port in use?)", s->cfg.bind_addr, port, what);
}

// socket in ascolto pubblicato per il ciclo di accept
static void svc_publish(SvServer* s, sock_t* slot, sock_t fd) {
    mx_lock(&s->svc_mx);
    *slot = fd;
    mx_unlock(&s->svc_mx);
}

// servizio fermato: niente nuove connessioni (il socket lo chiude il ciclo di accept), quelle aperte si chiudono
static void svc_unpublish(SvServer* s, sock_t* slot, int kind) {
    mx_lock(&s->svc_mx);
    if (*slot != BAD_SOCK) {
        if (s->n_to_close < 8) s->to_close[s->n_to_close++] = *slot;
        else sock_close(*slot);
        *slot = BAD_SOCK;
    }
    mx_unlock(&s->svc_mx);
    mx_lock(&s->conn_mx);
    for (int i = 0; s->conns && i < s->nslots; i++)
        if (s->conns[i] != BAD_SOCK && s->conn_kind[i] == kind) shutdown(s->conns[i], 2);
    mx_unlock(&s->conn_mx);
}

static void log_entry(SvServer* s, const char* client, const char* svc, const char* method, const char* path,
                      const char* detail, const char* user, int status, double ms, long long rows);

// un messaggio catturato: una riga nel registro
static void mail_logged(void* ud, const char* client, const char* from, const char* to, const char* subject, long id) {
    char det[200];
    snprintf(det, sizeof(det), "#%ld %s (from %s)", id, subject[0] ? subject : "(no subject)", from);
    log_entry((SvServer*)ud, client, "mail", "MAIL", to, det, "", 200, 0, 0);
}

// P4.11: Redis compatibile, solo su 127.0.0.1 (vedi server.h); i dati restano finché il server gira (anche spento e
// riacceso), come una cache
static bool svc_redis_start(SvServer* s, char* err, size_t errsz) {
    if (!s->redis && !(s->redis = resp_store_new((long long)s->cfg.redis_max_mb << 20))) { snprintf(err, errsz, "redis: out of memory"); return false; }
    int port;
    sock_t fd = listen_tcp("127.0.0.1", s->cfg.redis_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.redis_port, "Redis", err, errsz); return false; }
    s->redis_port = port;
    svc_publish(s, &s->redis_fd, fd);
    return true;
}

static bool svc_mail_start(SvServer* s, char* err, size_t errsz) {
    if (!s->mail) {
        char merr[300];
        s->mail = mail_store_open(s->mail_dir ? s->mail_dir : "mail", merr, sizeof(merr));
        if (!s->mail) { snprintf(err, errsz, "mail: %s", merr); return false; }
        mail_set_notify(s->mail, mail_logged, s);
        mail_set_limits(s->mail, 0, (long long)s->cfg.mail_max_mb << 20);
        if (!mail_set_relay(s->mail, s->mail_relay, s->mail_relay_ca, merr, sizeof(merr))) {
            mail_store_free(s->mail);
            s->mail = NULL;
            snprintf(err, errsz, "%s", merr);
            return false;
        }
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.mail_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.mail_port, "mail catcher", err, errsz); return false; }
    s->mail_port = port;
    svc_publish(s, &s->mail_fd, fd);
    return true;
}

static bool svc_https_start(SvServer* s, char* err, size_t errsz) {
    if (!s->tls) {
        char terr[300];
        s->tls = tls_create(s->cert_dir ? s->cert_dir : "certs", terr, sizeof(terr));
        if (!s->tls) { snprintf(err, errsz, "HTTPS: %s", terr); return false; }
        if (!sv_random_token(s->tls_secret, 24)) { snprintf(err, errsz, "HTTPS: no random source"); return false; }
        snprintf(s->tls_info, sizeof(s->tls_info), "%s, CA %s", tls_library(s->tls), tls_ca_path(s->tls));
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.https_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.https_port, "HTTPS", err, errsz); return false; }
    s->https_port = port;
    h2_set_enabled(s->cfg.http2);
    svc_publish(s, &s->https_fd, fd);
    return true;
}

static bool svc_mysql_start(SvServer* s, char* err, size_t errsz) {
    // TLS per il protocollo MySQL con la CA locale, se OpenSSL c'è (senza: connessioni in chiaro, come prima)
    if (!s->tls && s->cert_dir) {
        char terr[300];
        s->tls = tls_create(s->cert_dir, terr, sizeof(terr));
        if (s->tls && sv_random_token(s->tls_secret, 24))
            snprintf(s->tls_info, sizeof(s->tls_info), "%s, CA %s", tls_library(s->tls), tls_ca_path(s->tls));
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.mysql_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.mysql_port, "MySQL", err, errsz); return false; }
    s->mysql_port = port;
    mw_set_config(s->tls != NULL, s->cfg.max_mysql);
    svc_publish(s, &s->mysql_fd, fd);
#ifndef _WIN32
    if (s->cfg.mysql_socket && s->cfg.mysql_socket[0] && s->mysql_unix_fd == BAD_SOCK) {   // socket Unix (solo il proprietario)
        struct sockaddr_un ua;
        memset(&ua, 0, sizeof(ua));
        ua.sun_family = AF_UNIX;
        if (strlen(s->cfg.mysql_socket) < sizeof(ua.sun_path)) {
            snprintf(ua.sun_path, sizeof(ua.sun_path), "%s", s->cfg.mysql_socket);
            unlink(ua.sun_path);
            sock_t uf = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (uf != BAD_SOCK && bind(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 && chmod(ua.sun_path, 0600) == 0 && listen(uf, 64) == 0)
                svc_publish(s, &s->mysql_unix_fd, uf);
            else if (uf != BAD_SOCK) sock_close(uf);
        }
    }
#endif
    return true;
}

// impostazioni -d per i processi di quel php-cgi (cgi NULL = backend esterno: solo quelle che non dipendono dal binario)
static int php_ini_build(SvServer* s, const char* cgi, const char** ini, char (*ini_buf)[1400]) {
    int n_ini = 0;
    // PHP senza php.ini (lo zip di PHP per Windows): estensioni presenti e valori da sviluppo
    if (cgi) {
        int k = fcgi_zero_config(cgi, ini_buf + 2, 30);
        for (int i = 0; i < k; i++) ini[n_ini++] = ini_buf[2 + i];
        // un solo limite per gli upload (P2.4): quello del server (--max-body) vale anche per PHP, così un file
        // che il server accetta non viene scartato da post_max_size (e viceversa)
        unsigned mb = (unsigned)((s->cfg.max_body + (1u << 20) - 1) >> 20);
        snprintf(ini_buf[32], 1400, "post_max_size=%uM", mb);
        snprintf(ini_buf[33], 1400, "upload_max_filesize=%uM", mb);
        ini[n_ini++] = ini_buf[32];
        ini[n_ini++] = ini_buf[33];
    }
    if (s->mail_fd != BAD_SOCK) {                     // mail() di PHP verso la cattura delle email
#ifdef _WIN32
        snprintf(ini_buf[0], 1400, "SMTP=127.0.0.1");
        snprintf(ini_buf[1], 1400, "smtp_port=%d", s->mail_port);
        ini[n_ini++] = ini_buf[0];
        ini[n_ini++] = ini_buf[1];
#else
        char exe[1024];
        if (s->self_exe_path) snprintf(exe, sizeof(exe), "%s", s->self_exe_path);
        else if (!self_exe(exe, sizeof(exe))) exe[0] = '\0';
        if (exe[0] && !strchr(exe, '\'')) {
            snprintf(ini_buf[0], 1400, "sendmail_path='%s' --sendmail %d", exe, s->mail_port);
            ini[n_ini++] = ini_buf[0];
        }
#endif
    }
#ifndef _WIN32
    if (s->cfg.mysql_socket && s->cfg.mysql_socket[0] && n_ini + 2 <= 36) {   // mysqli('localhost') / PDO senza host
        snprintf(ini_buf[34], 1400, "mysqli.default_socket=%s", s->cfg.mysql_socket);
        snprintf(ini_buf[35], 1400, "pdo_mysql.default_socket=%s", s->cfg.mysql_socket);
        ini[n_ini++] = ini_buf[34];
        ini[n_ini++] = ini_buf[35];
    }
#endif
    return n_ini;
}

static bool svc_php_start(SvServer* s, char* err, size_t errsz) {
    if (!s->php_cgi_path && !s->php_fcgi_addr) { snprintf(err, errsz, "PHP: no php-cgi configured"); return false; }
    bool any_dir = s->static_dir != NULL;
    for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) any_dir = true;
    if (!any_dir) { snprintf(err, errsz, "PHP needs a web folder (--static DIR or --site NAME=DIR)"); return false; }
    char (*ini_buf)[1400] = calloc(36, 1400);            // (non per thread: P2.16; il pool copia le stringhe)
    if (!ini_buf) { snprintf(err, errsz, "out of memory"); return false; }
    const char* ini[36];
    int n_ini = php_ini_build(s, s->php_cgi_path, ini, ini_buf);
    char perr[300];
    FcgiPool* pool = s->php_fcgi_addr ? fcgi_pool_external(s->php_fcgi_addr, perr, sizeof(perr))
                                      : fcgi_pool_spawn(s->php_cgi_path, s->cfg.php_workers, ini, n_ini, perr, sizeof(perr));
    free(ini_buf);
    if (!pool) { snprintf(err, errsz, "PHP: %s", perr); return false; }
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++)
        if (!s->php_refs[i].pool) { s->php_refs[i].pool = pool; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
    s->php = pool;
    mx_unlock(&s->svc_mx);
    return true;
}

// P4.7: versione di PHP chiesta per la richiesta: quella del sito (--site-php), poi il file .php-version (o una riga
// "php X" di .tool-versions, come asdf) nella cartella del sito o, se è public/, in quella sopra. "" = predefinita
static bool php_version_file(const char* path, bool tool, char* out, size_t n) {
    FILE* f = fopen(path, "r" SV_FE);
    if (!f) return false;
    char line[256];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (tool) {
            if (strncmp(p, "php", 3) || (p[3] != ' ' && p[3] != '\t')) continue;
            p += 3;
            while (*p == ' ' || *p == '\t') p++;
        } else if (!strncasecmp(p, "php", 3)) { p += 3; if (*p == '-' || *p == '@') p++; }
        size_t k = 0;
        while (k + 1 < n && (isdigit((unsigned char)p[k]) || p[k] == '.')) { out[k] = p[k]; k++; }
        out[k] = '\0';
        found = k > 0 && fcgi_version_match(out, out);
        if (!tool) break;                                 // .php-version: solo la prima riga
    }
    fclose(f);
    if (!found) out[0] = '\0';
    return found;
}
// versione per il sito name (con nome: --site-php; NULL = cartella automatica) con radice root
static void php_site_version(SvServer* s, const char* name, const char* root, char* out, size_t n) {
    out[0] = '\0';
    if (name && name[0]) {
        const Site* st = find_site(s, name, strlen(name));
        if (st && st->php[0]) { snprintf(out, n, "%s", st->php); return; }
    }
    if (!root) return;
    char p[4200];
    snprintf(p, sizeof(p), "%.4000s/.php-version", root);
    if (php_version_file(p, false, out, n)) return;
    snprintf(p, sizeof(p), "%.4000s/.tool-versions", root);
    if (php_version_file(p, true, out, n)) return;
    size_t rl = strlen(root);
    if (rl > 7 && !strcmp(root + rl - 7, "/public")) {      // Laravel / Symfony: il progetto è la cartella sopra
        snprintf(p, sizeof(p), "%.*s/.php-version", (int)(rl - 7), root);
        if (php_version_file(p, false, out, n)) return;
        snprintf(p, sizeof(p), "%.*s/.tool-versions", (int)(rl - 7), root);
        php_version_file(p, true, out, n);
    }
}
// P4.24: segvault.json del progetto (nella cartella del sito o, se è public/, in quella sopra): versione di PHP e
// impostazioni -d in più ("extension=redis\nmemory_limit=1G", ordinate: la chiave del pool). false se non c'è
//   { "php": "8.3", "extensions": ["redis", "intl"], "ini": { "memory_limit": "1G", "display_errors": false } }
// Nomi di estensioni e chiavi solo [A-Za-z0-9_.], valori senza a capo (vanno a php-cgi come argomenti, senza shell):
// il resto si salta. Niente di più di quello che il codice del sito può già fare
static bool ini_name_ok(const char* s, size_t n) {
    if (!n || n > 64) return false;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '.') return false;
    return true;
}
static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
// segvault.json del progetto di root (nella cartella o sopra public/): l'oggetto JSON (json_free) e dove sta; NULL se
// non c'è o non è JSON valido (detto nel log)
static JsonVal* manifest_load(const char* root, char* where, size_t wn) {
    where[0] = '\0';
    if (!root) return NULL;
    char p[4200];
    FILE* f = NULL;
    size_t rl = strlen(root);
    snprintf(p, sizeof(p), "%.4000s/segvault.json", root);
    if (!(f = fopen(p, "rb" SV_FE)) && rl > 7 && !strcmp(root + rl - 7, "/public")) {
        snprintf(p, sizeof(p), "%.*s/segvault.json", (int)(rl - 7), root);
        f = fopen(p, "rb" SV_FE);
    }
    if (!f) return NULL;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char err[200];
    JsonVal* j = json_parse(buf, n, err, sizeof(err));
    if (!j || j->type != JSON_OBJECT) { json_free(j); fprintf(stderr, "[segvault.json] %s is not valid JSON: ignored (%s)\n", p, j ? "not an object" : err); return NULL; }
    snprintf(where, wn, "%s", p);
    return j;
}
static bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn) {
    ver[0] = extra[0] = '\0';
    JsonVal* j = manifest_load(root, where, wn);
    if (!j) return false;
    const JsonVal* v = json_get(j, "php");
    if (v && v->type == JSON_STRING && fcgi_version_match(v->str, v->str)) snprintf(ver, vn, "%.20s", v->str);
    else if (v && v->type == JSON_NUMBER && v->num_text) snprintf(ver, vn, "%.20s", v->num_text);   // "php": 8.3
    char* lines[80];
    int nl = 0;
    const JsonVal* ex = json_get(j, "extensions");
    for (int i = 0; ex && ex->type == JSON_ARRAY && i < ex->count && nl < 40; i++) {
        const JsonVal* e = &ex->items[i];
        if (e->type != JSON_STRING || !ini_name_ok(e->str, e->len)) continue;
        bool zend = !strcmp(e->str, "opcache") || !strcmp(e->str, "xdebug");   // estensioni Zend
        size_t l = e->len + 20;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", zend ? "zend_extension" : "extension", e->str); nl++; }
    }
    const JsonVal* ini = json_get(j, "ini");
    for (int i = 0; ini && ini->type == JSON_OBJECT && i < ini->count && nl < 80; i++) {
        const char* k = ini->keys[i];
        const JsonVal* x = &ini->items[i];
        char val[520];
        if (x->type == JSON_STRING && x->len < 500 && !memchr(x->str, '\n', x->len) && !memchr(x->str, '\r', x->len) && strlen(x->str) == x->len)
            snprintf(val, sizeof(val), "%s", x->str);
        else if (x->type == JSON_NUMBER && x->num_text) snprintf(val, sizeof(val), "%.500s", x->num_text);
        else if (x->type == JSON_BOOL) snprintf(val, sizeof(val), "%s", x->boolean ? "On" : "Off");
        else continue;
        if (!ini_name_ok(k, strlen(k))) continue;
        size_t l = strlen(k) + strlen(val) + 2;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", k, val); nl++; }
    }
    json_free(j);
    qsort(lines, (size_t)nl, sizeof(char*), cmp_str);
    size_t at = 0;
    for (int i = 0; i < nl; i++) {
        size_t l = strlen(lines[i]);
        if (at + l + 2 < en) { memcpy(extra + at, lines[i], l); at += l; extra[at++] = '\n'; }
        free(lines[i]);
    }
    if (at) at--;                                          // (senza l'ultimo a capo)
    extra[at] = '\0';
    return true;
}

static void php_wanted(SvServer* s, const Request* rq, char* out, size_t n) {
    php_site_version(s, rq->site[0] ? rq->site : NULL, rq->root, out, n);
}
// la versione ver ha chi la esegue: la predefinita (se se ne conosce la versione) o una delle altre
static bool php_installed(SvServer* s, const char* ver) {
    if (!ver || !ver[0]) return false;
    mx_lock(&s->svc_mx);
    bool ok = s->php_ver[0] && fcgi_version_match(ver, s->php_ver);
    for (int i = 0; i < s->npv && !ok; i++) ok = fcgi_version_match(ver, s->pv[i].ver);
    mx_unlock(&s->svc_mx);
    return ok;
}

static FcgiPool* php_acquire_pool(SvServer* s, FcgiPool* p) {   // con svc_mx
    for (int i = 0; p && i < PHP_REFS; i++) if (s->php_refs[i].pool == p) s->php_refs[i].refs++;
    return p;
}
// pool per la versione want ("" = predefinita), avviato qui se è la prima richiesta che la vuole. NULL: PHP spento o
// la versione non parte (err). used: la versione che risponde ("" = predefinita, versione non nota)
static FcgiPool* php_acquire(SvServer* s, const char* want, char* used, size_t un, char* err, size_t errsz) {
    used[0] = '\0';
    mx_lock(&s->svc_mx);
    FcgiPool* def = s->php;
    int k = -1;
    if (def && want[0] && !s->php_fcgi_addr && !(s->php_ver[0] && fcgi_version_match(want, s->php_ver)))
        for (int i = 0; i < s->npv && k < 0; i++) if (fcgi_version_match(want, s->pv[i].ver)) k = i;
    if (!def || k < 0) {
        bool warn = false;
        if (def && want[0] && !(s->php_ver[0] && fcgi_version_match(want, s->php_ver))) {   // chiesta e non installata
            int w = 0;
            while (w < PHP_VERS && s->pv_warned[w][0] && strcmp(s->pv_warned[w], want)) w++;
            if (w < PHP_VERS && !s->pv_warned[w][0]) { snprintf(s->pv_warned[w], sizeof(s->pv_warned[w]), "%s", want); warn = true; }
        }
        if (def) snprintf(used, un, "%s", s->php_ver);
        FcgiPool* p = php_acquire_pool(s, def);
        mx_unlock(&s->svc_mx);
        if (warn) fprintf(stderr, "[php] PHP %s is asked for (site setting or .php-version) but not installed: using %s%s\n",
                          want, s->php_ver[0] ? "PHP " : "the default PHP", s->php_ver);
        if (!def) snprintf(err, errsz, "PHP was turned off");
        return p;
    }
    snprintf(used, un, "%s", s->pv[k].ver);
    FcgiPool* p = php_acquire_pool(s, s->pv[k].pool);
    bool failed = s->pv[k].failed;
    if (failed) snprintf(err, errsz, "%s", s->pv[k].err);
    mx_unlock(&s->svc_mx);
    if (p || failed) return p;
    // primo uso di questa versione: i suoi processi, con le stesse impostazioni della predefinita
    mx_lock(&s->pv_mx);
    mx_lock(&s->svc_mx);
    p = php_acquire_pool(s, s->pv[k].pool);
    failed = s->pv[k].failed;
    char* path = s->pv[k].path;
    mx_unlock(&s->svc_mx);
    if (!p && !failed) {
        char (*buf)[1400] = malloc(36 * 1400);
        const char* ini[36];
        char perr[300] = "out of memory";
        FcgiPool* np = buf ? fcgi_pool_spawn(path, s->cfg.php_workers, ini, php_ini_build(s, path, ini, buf), perr, sizeof(perr)) : NULL;
        free(buf);
        mx_lock(&s->svc_mx);
        if (np && s->php == def) {                        // (PHP non è stato fermato nel frattempo)
            for (int i = 0; i < PHP_REFS; i++)
                if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
            s->pv[k].pool = np;
            p = php_acquire_pool(s, np);
            np = NULL;
        } else if (!np) {
            s->pv[k].failed = true;
            // prima in un buffer locale: GCC 13 (ubuntu-24.04, la build della release) non sa escludere che ver, nella
            // stessa struttura della destinazione, si sovrapponga (-Wrestrict)
            char msg[sizeof(s->pv[k].err)];
            snprintf(msg, sizeof(msg), "PHP %s: %.180s", s->pv[k].ver, perr);
            memcpy(s->pv[k].err, msg, sizeof(msg));
            snprintf(err, errsz, "%s", msg);
        } else snprintf(err, errsz, "PHP was turned off");
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s (%s)\n", s->pv[k].ver, path);
    }
    mx_unlock(&s->pv_mx);
    return p;
}

static void php_release(SvServer* s, FcgiPool* p) {
    FcgiPool* dead = NULL;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++)
        if (s->php_refs[i].pool == p) {
            s->php_refs[i].refs--;
            if (s->php_refs[i].retired && s->php_refs[i].refs <= 0) { dead = p; s->php_refs[i].pool = NULL; }
        }
    mx_unlock(&s->svc_mx);
    fcgi_pool_free(dead);                              // i processi php-cgi del pool fermato
}

// P4.8: la richiesta chiede il debugger? Come Xdebug con start_with_request=trigger: il cookie XDEBUG_SESSION o
// XDEBUG_TRIGGER (quello delle estensioni del browser e di PhpStorm) o lo stesso nome nella query string
// (anche XDEBUG_SESSION_START). Un campo di un POST non conta: il corpo non si legge prima di scegliere il pool
static bool xd_name(const char* n, size_t l) {
    return (l == 14 && !memcmp(n, "XDEBUG_SESSION", 14)) || (l == 14 && !memcmp(n, "XDEBUG_TRIGGER", 14)) ||
           (l == 20 && !memcmp(n, "XDEBUG_SESSION_START", 20));
}
static bool php_xdebug_trigger(const Request* rq) {
    for (const char* q = rq->query; *q; ) {
        size_t l = strcspn(q, "&");
        if (xd_name(q, strcspn(q, "=&"))) return true;
        q += l;
        if (*q) q++;
    }
    for (const char* line = rq->headers; line && *line; ) {
        const char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        if (l > 7 && !strncasecmp(line, "Cookie:", 7)) {
            for (const char* c = line + 7; c < line + l; ) {
                while (c < line + l && (*c == ' ' || *c == '\t' || *c == ';')) c++;
                size_t k = 0;
                while (c + k < line + l && c[k] != '=' && c[k] != ';') k++;
                if (k != 20 && xd_name(c, k)) return true;      // (XDEBUG_SESSION_START è solo un parametro)
                while (c < line + l && *c != ';') c++;
            }
        }
        line += l;
        if (*line == '\r') line += 2;
    }
    return false;
}

// il gemello con Xdebug del pool base (preso con php_acquire), avviato qui se è la prima richiesta che lo vuole.
// Torna quello da usare: il gemello (e base viene lasciato) o base stesso se Xdebug non c'è per quella versione
static FcgiPool* php_xd_swap(SvServer* s, FcgiPool* base, const char* ver) {
    if (s->php_fcgi_addr) return base;                    // backend esterno: le sue estensioni non sono nostre
    mx_lock(&s->svc_mx);
    PhpXd* x = NULL;
    const char* path = NULL;
    if (base == s->php) { x = &s->php_xd; path = s->php_cgi_path; }
    for (int k = 0; !x && k < s->npv; k++) if (base == s->pv[k].pool) { x = &s->pv[k].xd; path = s->pv[k].path; }
    FcgiPool* p = x ? php_acquire_pool(s, x->pool) : NULL;
    int state = x ? x->state : -1;
    mx_unlock(&s->svc_mx);
    if (p) { php_release(s, base); return p; }
    if (state < 0 || !path) return base;
    mx_lock(&s->pv_mx);                                   // un avvio alla volta (come le versioni, P4.7)
    mx_lock(&s->svc_mx);
    p = php_acquire_pool(s, x->pool);
    state = x->state;
    FcgiPool* def = s->php;
    mx_unlock(&s->svc_mx);
    if (!p && state == 0) {
        char (*buf)[1400] = malloc(40 * 1400);
        const char* ini[40];
        char perr[300] = "out of memory", zend[1400] = "";
        FcgiPool* np = NULL;
        bool have = false;
        if (buf) {
            int n = php_ini_build(s, path, ini, buf);
            have = fcgi_xdebug_find(path, ini, n, zend, sizeof(zend));
            if (have) {
                if (zend[0]) { snprintf(buf[36], 1400, "%s", zend); ini[n++] = buf[36]; }
                ini[n++] = "xdebug.mode=debug,develop";
                ini[n++] = "xdebug.start_with_request=trigger";
                np = fcgi_pool_spawn(path, s->cfg.php_workers, ini, n, perr, sizeof(perr));
            }
        }
        free(buf);
        mx_lock(&s->svc_mx);
        if (np && s->php == def && def) {                 // (PHP non è stato fermato nel frattempo)
            for (int i = 0; i < PHP_REFS; i++)
                if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
            x->pool = np;
            x->state = 1;
            p = php_acquire_pool(s, np);
            np = NULL;
        } else if (s->php == def && def) x->state = -1;
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        const char* v = ver && ver[0] ? ver : "";
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s%swith Xdebug for the requests that ask for it (%s)\n", v, v[0] ? " " : "", path);
        else if (!p && !have) fprintf(stderr, "[php] a request asks for Xdebug (XDEBUG_SESSION / XDEBUG_TRIGGER) but it is not installed for "
                                      "PHP %s%s(%s): served without the debugger\n", v, v[0] ? " " : "", path);
        else if (!p) fprintf(stderr, "[php] PHP %s%swith Xdebug does not start: %s\n", v, v[0] ? " " : "", perr);
    }
    mx_unlock(&s->pv_mx);
    if (!p) return base;
    php_release(s, base);
    return p;
}

// P4.24: il pool della versione di base con le impostazioni extra (righe "k=v" separate da a capo), avviato qui alla
// prima richiesta che le vuole. Torna quello da usare (base viene lasciato) o base stesso se non si può
static FcgiPool* php_cfg_swap(SvServer* s, FcgiPool* base, const char* extra, const char* ver, const char* where) {
    if (s->php_fcgi_addr) return base;                    // backend esterno: le sue impostazioni sono sue
    mx_lock(&s->svc_mx);
    const char* path = base == s->php ? s->php_cgi_path : NULL;
    for (int k = 0; !path && k < s->npv; k++) if (base == s->pv[k].pool) path = s->pv[k].path;
    char key[2200];
    snprintf(key, sizeof(key), "%.1000s\x1f%s", path ? path : "", extra);
    int slot = -1, free_slot = -1;
    for (int i = 0; i < PHP_CFG; i++) {
        if (s->pcfg[i].key && !strcmp(s->pcfg[i].key, key)) slot = i;
        else if (!s->pcfg[i].key && free_slot < 0) free_slot = i;
    }
    FcgiPool* p = slot >= 0 ? php_acquire_pool(s, s->pcfg[slot].pool) : NULL;
    bool failed = slot >= 0 && s->pcfg[slot].failed;
    if (p) s->pcfg[slot].last = now_ms();
    bool warn_full = slot < 0 && free_slot < 0 && !s->pcfg_full_warned;
    if (warn_full) s->pcfg_full_warned = true;
    mx_unlock(&s->svc_mx);
    if (p) { php_release(s, base); return p; }
    if (failed || !path) return base;
    if (warn_full) { fprintf(stderr, "[php] more than %d different segvault.json settings at once: %s runs with the plain PHP\n", PHP_CFG, where); return base; }
    if (slot < 0 && free_slot < 0) return base;
    mx_lock(&s->pv_mx);                                   // un avvio alla volta (come le versioni e Xdebug)
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_CFG && slot < 0; i++) if (s->pcfg[i].key && !strcmp(s->pcfg[i].key, key)) slot = i;
    p = slot >= 0 ? php_acquire_pool(s, s->pcfg[slot].pool) : NULL;
    failed = slot >= 0 && s->pcfg[slot].failed;
    FcgiPool* def = s->php;
    mx_unlock(&s->svc_mx);
    if (!p && !failed) {
        char (*buf)[1400] = malloc(36 * 1400);
        const char* ini[36 + 80];
        char* ex = strdup(extra);
        char perr[300] = "out of memory";
        FcgiPool* np = NULL;
        if (buf && ex) {
            int n = php_ini_build(s, path, ini, buf);
            for (char* l = strtok(ex, "\n"); l && n < 36 + 80; l = strtok(NULL, "\n")) ini[n++] = l;   // (dopo: vincono le loro)
            np = fcgi_pool_spawn(path, s->cfg.php_workers, ini, n, perr, sizeof(perr));
        }
        free(buf);
        free(ex);
        mx_lock(&s->svc_mx);
        if (s->php == def && def) {                       // (PHP non è stato fermato nel frattempo)
            if (slot < 0) for (int i = 0; i < PHP_CFG && slot < 0; i++) if (!s->pcfg[i].key) slot = i;
            if (slot >= 0) {
                if (!s->pcfg[slot].key) s->pcfg[slot].key = strdup(key);
                if (np) {
                    for (int i = 0; i < PHP_REFS; i++)
                        if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
                    s->pcfg[slot].pool = np;
                    s->pcfg[slot].last = now_ms();
                    p = php_acquire_pool(s, np);
                    np = NULL;
                } else s->pcfg[slot].failed = true;
            }
        }
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s with the settings of %s\n", ver && ver[0] ? ver : "", where);
        else if (!p) fprintf(stderr, "[php] PHP with the settings of %s does not start: %s (served by the plain PHP)\n", where, perr);
    }
    mx_unlock(&s->pv_mx);
    if (!p) return base;
    php_release(s, base);
    return p;
}

// P4.10: una riga di un processo dei siti nel registro (servizio "proc") e, senza --quiet, sullo stderr
static void proc_logged(void* ud, const char* name, const char* line, bool event) {
    SvServer* s = ud;
    // P4.12: cloudflared scrive l'indirizzo del tunnel quick in un riquadro: "|  https://a-b-c.trycloudflare.com  |"
    const char* u = !event && !strcmp(name, "share") ? strstr(line, "https://") : NULL;
    if (u && strstr(u, ".trycloudflare.com")) {
        size_t ul = strcspn(u, " |\t");
        mx_lock(&s->svc_mx);
        bool fresh = strncmp(s->share_url, u, ul) || s->share_url[ul];
        if (fresh) snprintf(s->share_url, sizeof(s->share_url), "%.*s", (int)(ul < 190 ? ul : 190), u);
        mx_unlock(&s->svc_mx);
        if (fresh) fprintf(stderr, "[share] %s is public at %.*s (only the site: the API and the admin pages answer 403)\n",
                           s->share_host, (int)(ul < 190 ? ul : 190), u);
    }
    if (!s->cfg.quiet || event) fprintf(stderr, "[%s] %s\n", name, line);
    log_entry(s, "", "proc", name, line, event ? "process" : "", "", event ? 200 : 0, 0, 0);
}

// P4.10: i "procs" del segvault.json del progetto di root, alla prima richiesta al sito (con --allow-procs)
//   "procs": [ { "name": "vite", "command": "npm run dev", "port": 5173 }, "php artisan queue:work" ]
static void proj_procs(SvServer* s, const char* root) {
    if (!root || !s->psup) return;
    mx_lock(&s->svc_mx);
    bool seen = false;
    for (int i = 0; i < s->n_proc_roots && !seen; i++) seen = !strcmp(s->proc_roots[i], root);
    if (!seen && s->n_proc_roots < 64) s->proc_roots[s->n_proc_roots++] = strdup(root);
    mx_unlock(&s->svc_mx);
    if (seen) return;
    char where[4200];
    JsonVal* j = manifest_load(root, where, sizeof(where));
    const JsonVal* ps = j ? json_get(j, "procs") : NULL;
    if (ps && ps->type == JSON_ARRAY && ps->count > 0 && !s->cfg.allow_procs)
        fprintf(stderr, "[procs] %s lists %d process(es): start the server with --allow-procs to run them\n", where, ps->count);
    for (int i = 0; ps && ps->type == JSON_ARRAY && s->cfg.allow_procs && i < ps->count && i < 16; i++) {
        const JsonVal* e = &ps->items[i];
        const char* cmd = e->type == JSON_STRING ? e->str : NULL;
        const char* nm = NULL;
        int port = 0;
        if (e->type == JSON_OBJECT) {
            const JsonVal* c = json_get(e, "command"), *n = json_get(e, "name"), *pt = json_get(e, "port");
            cmd = c && c->type == JSON_STRING ? c->str : NULL;
            nm = n && n->type == JSON_STRING ? n->str : NULL;
            port = pt && pt->type == JSON_NUMBER && pt->number > 0 && pt->number < 65536 ? (int)pt->number : 0;
        }
        if (!cmd || !cmd[0] || strchr(cmd, '\n')) continue;
        char key[4400], cwd[4200];
        snprintf(cwd, sizeof(cwd), "%s", where);
        char* sl = strrchr(cwd, '/');
        if (sl) *sl = '\0';                               // la cartella di segvault.json
        snprintf(key, sizeof(key), "%.4100s#%d", where, i);
        procs_ensure(s->psup, key, nm ? nm : cmd, cmd, cwd, port);
    }
    json_free(j);
}

// P4.24: i pool dei segvault.json senza richieste da php_idle_ms si fermano (ripartono alla richiesta seguente)
static void php_cfg_reap(SvServer* s) {
    double idle = s->cfg.php_idle_ms > 0 ? s->cfg.php_idle_ms : 10 * 60 * 1000.0, now = now_ms();
    FcgiPool* dead[PHP_CFG];
    int nd = 0;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_CFG; i++) {
        PhpCfg* c = &s->pcfg[i];
        if (!c->key || !c->pool || now - c->last < idle) continue;
        for (int r = 0; r < PHP_REFS; r++)
            if (s->php_refs[r].pool == c->pool && !s->php_refs[r].retired) {
                s->php_refs[r].retired = true;
                if (s->php_refs[r].refs <= 0) { dead[nd++] = c->pool; s->php_refs[r].pool = NULL; }
            }
        free(c->key);
        memset(c, 0, sizeof(*c));
    }
    mx_unlock(&s->svc_mx);
    for (int i = 0; i < nd; i++) fcgi_pool_free(dead[i]);
}

// ferma la predefinita e le altre versioni (con richieste in corso: alla fine dell'ultima)
static void svc_php_stop(SvServer* s) {
    FcgiPool* dead[PHP_REFS];
    int nd = 0;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++) {
        FcgiPool* p = s->php_refs[i].pool;
        if (!p || s->php_refs[i].retired) continue;
        bool ours = p == s->php || p == s->php_xd.pool;
        for (int k = 0; k < s->npv && !ours; k++) ours = p == s->pv[k].pool || p == s->pv[k].xd.pool;
        for (int k = 0; k < PHP_CFG && !ours; k++) ours = p == s->pcfg[k].pool;
        if (!ours) continue;
        s->php_refs[i].retired = true;
        if (s->php_refs[i].refs <= 0) { dead[nd++] = p; s->php_refs[i].pool = NULL; }
    }
    s->php = NULL;
    for (int k = 0; k < s->npv; k++) { s->pv[k].pool = NULL; s->pv[k].failed = false; memset(&s->pv[k].xd, 0, sizeof(PhpXd)); }
    memset(&s->php_xd, 0, sizeof(s->php_xd));          // (Xdebug installato nel frattempo: si riprova)
    for (int k = 0; k < PHP_CFG; k++) { free(s->pcfg[k].key); memset(&s->pcfg[k], 0, sizeof(s->pcfg[k])); }
    s->pcfg_full_warned = false;
    memset(s->pv_warned, 0, sizeof(s->pv_warned));
    mx_unlock(&s->svc_mx);
    for (int i = 0; i < nd; i++) fcgi_pool_free(dead[i]);
}

bool sv_server_service(SvServer* s, SvService svc, bool on, char* err, size_t errsz) {
    err[0] = '\0';
    if (sv_server_service_on(s, svc) == on) return true;
    switch (svc) {
    case SV_SVC_PHP:
        if (!on) { svc_php_stop(s); return true; }
        return svc_php_start(s, err, errsz);
    case SV_SVC_MYSQL:
        if (!on) {
            svc_unpublish(s, &s->mysql_unix_fd, CK_MYSQL);
            svc_unpublish(s, &s->mysql_fd, CK_MYSQL);
            return true;
        }
        return svc_mysql_start(s, err, errsz);
    case SV_SVC_MAIL: {
        bool ok = true;
        if (!on) svc_unpublish(s, &s->mail_fd, CK_SMTP);
        else ok = svc_mail_start(s, err, errsz);
        // mail() di PHP sa dove mandare la posta solo all'avvio dei processi: si riavviano
        if (ok && s->php && s->php_cgi_path) { char e2[300]; svc_php_stop(s); svc_php_start(s, e2, sizeof(e2)); }
        return ok;
    }
    case SV_SVC_HTTPS:
        if (!on) { svc_unpublish(s, &s->https_fd, CK_TLS); return true; }
        return svc_https_start(s, err, errsz);
    case SV_SVC_REDIS:
        if (!on) { svc_unpublish(s, &s->redis_fd, CK_REDIS); return true; }
        return svc_redis_start(s, err, errsz);
    }
    snprintf(err, errsz, "unknown service");
    return false;
}

bool sv_server_service_on(const SvServer* s, SvService svc) {
    switch (svc) {
    case SV_SVC_PHP:   return s->php != NULL;
    case SV_SVC_MYSQL: return s->mysql_fd != BAD_SOCK;
    case SV_SVC_MAIL:  return s->mail_fd != BAD_SOCK;
    case SV_SVC_HTTPS: return s->https_fd != BAD_SOCK;
    case SV_SVC_REDIS: return s->redis_fd != BAD_SOCK;
    }
    return false;
}

SvServer* sv_server_start(const SvServerConfig* cfg, char* err, size_t errsz) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { snprintf(err, errsz, "WSAStartup failed"); return NULL; }
#endif
    // tutte le porte occupate in un messaggio solo (con chi le usa), prima di avviare qualcosa
    if (sv_ports_check(cfg, err, errsz)) {
#ifdef _WIN32
        WSACleanup();
#endif
        return NULL;
    }
    SvServer* s = calloc(1, sizeof(SvServer));
    if (!s) { snprintf(err, errsz, "out of memory"); return NULL; }
    s->listen_fd = BAD_SOCK;
    s->mysql_fd = BAD_SOCK;
    s->mail_fd = BAD_SOCK;
    s->redis_fd = BAD_SOCK;
    s->https_fd = BAD_SOCK;
    s->mysql_unix_fd = BAD_SOCK;
    s->listen6_fd = BAD_SOCK;
    s->cfg = *cfg;
    if (!s->cfg.bind_addr) s->cfg.bind_addr = "127.0.0.1";
    if (!s->cfg.max_body) s->cfg.max_body = 128u << 20;
    s->max_header = s->cfg.max_header ? s->cfg.max_header : MAX_HEADER;
    if (s->max_header < 4096) s->max_header = 4096;
    if (s->cfg.max_clients <= 0) s->cfg.max_clients = cfg->https ? 256 : 64;   // HTTPS: ogni connessione ne usa almeno due
    // budget separati (P2.16): 64 client MySQL inattivi non tolgono più il posto ai siti, e viceversa
    if (s->cfg.max_mysql <= 0) s->cfg.max_mysql = 151;
    if (s->cfg.max_smtp <= 0) s->cfg.max_smtp = 16;
    if (s->cfg.max_clients > 100000) s->cfg.max_clients = 100000;
    if (s->cfg.max_mysql > 100000) s->cfg.max_mysql = 100000;
    if (s->cfg.max_smtp > 10000) s->cfg.max_smtp = 10000;
    s->nslots = s->cfg.max_clients + s->cfg.max_mysql + s->cfg.max_smtp + MAX_REDIS_CONNS;
    s->token      = cfg->token && cfg->token[0] ? strdup(cfg->token) : NULL;
    s->root_pw    = !s->token && cfg->root_password && cfg->root_password[0] ? strdup(cfg->root_password) : NULL;
    s->cors       = cfg->cors_origin && cfg->cors_origin[0] ? strdup(cfg->cors_origin) : NULL;
    s->default_db = cfg->default_db && cfg->default_db[0] ? strdup(cfg->default_db) : NULL;
    if (cfg->static_dir && cfg->static_dir[0]) {
        s->static_dir = strdup(cfg->static_dir);
        size_t l = s->static_dir ? strlen(s->static_dir) : 0;
        while (l > 1 && (s->static_dir[l - 1] == '/' || s->static_dir[l - 1] == '\\')) s->static_dir[--l] = '\0';
    }
    s->conns = malloc(sizeof(sock_t) * (size_t)s->nslots);
    s->conn_kind = calloc((size_t)s->nslots, 1);
    s->conn_addr = calloc((size_t)s->nslots, sizeof(uint64_t));
    s->conn_idle = calloc((size_t)s->nslots, sizeof(*s->conn_idle));
    s->procs = calloc((size_t)s->nslots, sizeof(MyProc));
    s->listen_fd = BAD_SOCK;
    s->mysql_fd = BAD_SOCK;
    mx_init(&s->conn_mx);
    mx_init(&s->exec_mx);
    mx_init(&s->svc_mx);
    mx_init(&s->pv_mx);
    if (!admin_key_load(s)) { snprintf(err, errsz, "cannot create the admin key (random source or %s)", s->cfg.admin_key_file ? s->cfg.admin_key_file : "memory"); sv_server_free(s); return NULL; }
    s->cfg.admin_key_file = NULL;                     // (stringa di chi chiama: serve solo qui)
    #define DUP(x) ((x) && (x)[0] ? strdup(x) : NULL)
    s->php_cgi_path = DUP(cfg->php_cgi);
    if (s->php_cgi_path) fcgi_version_from_path(s->php_cgi_path, s->php_ver, sizeof(s->php_ver));
    // P4.7: le altre versioni (una per maggiore.minore, non quella predefinita)
    for (int i = 0; s->php_cgi_path && i < cfg->n_php_versions && s->npv < PHP_VERS; i++) {
        const SvPhpVersion* v = &cfg->php_versions[i];
        if (!v->version || !v->php_cgi || !fcgi_version_match(v->version, v->version)) continue;
        if (!strcmp(v->php_cgi, s->php_cgi_path)) { if (!s->php_ver[0]) snprintf(s->php_ver, sizeof(s->php_ver), "%s", v->version); continue; }
        if (s->php_ver[0] && fcgi_version_match(v->version, s->php_ver)) continue;
        bool dup = false;
        for (int k = 0; k < s->npv; k++) dup = dup || fcgi_version_match(v->version, s->pv[k].ver);
        if (dup) continue;
        snprintf(s->pv[s->npv].ver, sizeof(s->pv[0].ver), "%s", v->version);
        if (!(s->pv[s->npv].path = strdup(v->php_cgi))) break;
        s->npv++;
    }
    s->cfg.php_versions = NULL;
    s->cfg.n_php_versions = 0;
    s->php_fcgi_addr = DUP(cfg->php_fcgi);
    s->mail_dir = DUP(cfg->mail_dir);
    s->cert_dir = DUP(cfg->cert_dir);
    s->self_exe_path = DUP(cfg->self_exe);
    s->mail_relay = DUP(cfg->mail_relay);
    s->mail_relay_ca = DUP(cfg->mail_relay_ca);
    #undef DUP
    s->cfg.php_cgi = s->cfg.php_fcgi = s->cfg.mail_dir = s->cfg.cert_dir = s->cfg.self_exe = NULL;
    s->cfg.mail_relay = s->cfg.mail_relay_ca = NULL;
    if (!s->conns || !s->conn_kind || !s->conn_idle) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
    for (int i = 0; i < s->nslots; i++) s->conns[i] = BAD_SOCK;
    s->started_ms = now_ms();
    if (s->default_db && !valid_ident(s->default_db)) { snprintf(err, errsz, "invalid default database name"); sv_server_free(s); return NULL; }
    if (cfg->audit_file && cfg->audit_file[0]) {
#ifndef _WIN32
        {   // le query (con i valori): solo il proprietario
            int afd = open(cfg->audit_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
            s->audit = afd >= 0 ? fdopen(afd, "a") : NULL;
            if (afd >= 0 && !s->audit) close(afd);
        }
#else
        s->audit = fopen(cfg->audit_file, "a" SV_FE);
#endif
        if (!s->audit) { snprintf(err, errsz, "cannot open the audit log %.200s: %s", cfg->audit_file, strerror(errno)); sv_server_free(s); return NULL; }
    }
    s->cfg.audit_file = NULL;                              // il file è già aperto: la stringa non serve più
    if (cfg->n_sites > 0) {
        s->sites = calloc((size_t)cfg->n_sites, sizeof(Site));
        if (!s->sites) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
        for (int i = 0; i < cfg->n_sites; i++) {
            const char* nm = cfg->sites[i].name ? cfg->sites[i].name : "";
            const char* tg = cfg->sites[i].target ? cfg->sites[i].target : "";
            Site* st = &s->sites[s->n_sites];
            size_t nl = strlen(nm);
            bool ok = nl > 0 && nl < sizeof(st->name) && nm[0] != '.' && nm[nl - 1] != '.' && !strstr(nm, "..");
            for (size_t k = 0; k < nl && ok; k++) ok = isalnum((unsigned char)nm[k]) || nm[k] == '-' || nm[k] == '_' || nm[k] == '.';
            if (!ok) { snprintf(err, errsz, "invalid site name '%.100s' (letters, digits, '-', '_' and dots)", nm); sv_server_free(s); return NULL; }
            for (size_t k = 0; k <= nl; k++) st->name[k] = (char)tolower((unsigned char)nm[k]);
            if (find_site(s, st->name, nl)) { snprintf(err, errsz, "site '%.100s' given twice", nm); sv_server_free(s); return NULL; }
            const char* pv = cfg->sites[i].php;
            if (pv && pv[0]) {                            // P4.7: "8.3", "8.3.12"
                if (strlen(pv) >= sizeof(st->php) || !fcgi_version_match(pv, pv)) {
                    snprintf(err, errsz, "site %.100s: invalid PHP version '%.30s' (e.g. 8.3)", nm, pv);
                    sv_server_free(s); return NULL;
                }
                snprintf(st->php, sizeof(st->php), "%s", pv);
            }
            if (cfg->sites[i].proc && cfg->sites[i].proc[0] && !(st->proc = strdup(cfg->sites[i].proc))) {
                snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL;
            }
            if (!strncasecmp(tg, "http", 4) || strspn(tg, "0123456789") == strlen(tg) || (strchr(tg, ':') && !path_is(tg, S_IFDIR))) {
                if (!px_parse_target(tg, st->phost, sizeof(st->phost), &st->pport)) {
                    snprintf(err, errsz, "site %.100s: invalid address '%.200s' (e.g. http://127.0.0.1:5173)", nm, tg);
                    sv_server_free(s); return NULL;
                }
            } else {
                if (!path_is(tg, S_IFDIR)) { snprintf(err, errsz, "site %.100s: folder not found: %.200s", nm, tg); sv_server_free(s); return NULL; }
                st->dir = strdup(tg);
                if (!st->dir) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
                size_t dl = strlen(st->dir);
                while (dl > 1 && (st->dir[dl - 1] == '/' || st->dir[dl - 1] == '\\')) st->dir[--dl] = '\0';
            }
            s->n_sites++;
        }
    }
    s->cfg.sites = NULL;
    // P4.10: i processi dei siti partono con il server
    s->psup = procs_create(proc_logged, s);
    for (int i = 0; s->psup && i < s->n_sites; i++)
        if (s->sites[i].proc) {
            char key[160];
            snprintf(key, sizeof(key), "site:%s", s->sites[i].name);
            procs_ensure(s->psup, key, s->sites[i].name, s->sites[i].proc, s->sites[i].dir, s->sites[i].dir ? 0 : s->sites[i].pport);
        }
    // cartella del sito in forma assoluta (DOCUMENT_ROOT di PHP)
    if (s->static_dir) {
        char abs[4096] = "";
#ifdef _WIN32
        if (!_fullpath(abs, s->static_dir, sizeof(abs))) abs[0] = '\0';
        for (char* q = abs; *q; q++) if (*q == '\\') *q = '/';
#else
        if (!realpath(s->static_dir, abs)) abs[0] = '\0';
#endif
        if (!abs[0] && (cfg->php_cgi || cfg->php_fcgi)) { snprintf(err, errsz, "web folder not found: %.200s", s->static_dir); sv_server_free(s); return NULL; }
        size_t al = strlen(abs);
        while (al > 1 && abs[al - 1] == '/') abs[--al] = '\0';
        if (abs[0]) s->doc_root = strdup(abs);
    }
    // BACKUP TO da SQL non può scrivere nelle cartelle servite (CR-B6)
    if (s->static_dir) db_backup_protect(s->static_dir, true);
    for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) db_backup_protect(s->sites[i].dir, true);
    s->bk_protected = true;
    if (cfg->mail && !svc_mail_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if (cfg->redis && !svc_redis_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if (cfg->https && !svc_https_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if ((s->php_cgi_path || s->php_fcgi_addr) && !cfg->php_start_off && !svc_php_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    {
        const char* ap = cfg->api_prefix ? cfg->api_prefix : API_PREFIX;
        if (!strcmp(ap, "none") || !strcmp(ap, "off")) ap = "";
        while (*ap == '/') ap++;
        size_t l = strlen(ap);
        while (l > 0 && ap[l - 1] == '/') l--;
        bool ok = l < sizeof(s->api) - 2;
        for (size_t i = 0; i < l && ok; i++) {
            char c = ap[i];
            ok = isalnum((unsigned char)c) || c == '/' || c == '_' || c == '-' || c == '.';
            if (c == '.' && (i == 0 || ap[i - 1] == '/')) ok = false;          // niente "/." (file nascosti, "..")
        }
        if (!ok) { snprintf(err, errsz, "invalid API prefix '%.100s' (e.g. /api/v1, /_segvault, none)", cfg->api_prefix); sv_server_free(s); return NULL; }
        if (l) snprintf(s->api, sizeof(s->api), "/%.*s", (int)l, ap);
        s->cfg.api_prefix = NULL;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)cfg->port);
    addr.sin_addr.s_addr = inet_addr(s->cfg.bind_addr);
    if (addr.sin_addr.s_addr == INADDR_NONE && strcmp(s->cfg.bind_addr, "255.255.255.255")) {
        snprintf(err, errsz, "invalid IPv4 address '%s'", s->cfg.bind_addr);
        sv_server_free(s);
        return NULL;
    }
    s->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s->listen_fd == BAD_SOCK) { snprintf(err, errsz, "socket() failed"); sv_server_free(s); return NULL; }
    int one = 1;
#ifndef _WIN32
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));   // riavvio rapido sulla stessa porta
#else
    setsockopt(s->listen_fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
#endif
    if (bind(s->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        snprintf(err, errsz, "cannot listen on %s:%d (port in use?)", s->cfg.bind_addr, cfg->port);
        sv_server_free(s);
        return NULL;
    }
    if (listen(s->listen_fd, 64) != 0) { snprintf(err, errsz, "listen() failed"); sv_server_free(s); return NULL; }
    socklen_t al = sizeof(addr);
    getsockname(s->listen_fd, (struct sockaddr*)&addr, &al);
    s->port = ntohs(addr.sin_port);
    if (cfg->share && cfg->share[0] && s->psup) {         // P4.12: il tunnel pubblico (serve la porta: qui)
        const char* nm = cfg->share;
        bool ok = strlen(nm) < 100;
        for (const char* q = nm; *q && ok; q++) ok = isalnum((unsigned char)*q) || *q == '-' || *q == '_' || *q == '.';
        if (!ok) { snprintf(err, errsz, "--share: invalid site name '%.100s'", nm); sv_server_free(s); return NULL; }
        char cf[1024] = "";
        const char* env = getenv("SEGVAULT_CLOUDFLARED");
        if (env && env[0]) { if (path_is(env, S_IFREG)) snprintf(cf, sizeof(cf), "%s", env); }
        else {
#ifdef _WIN32
            const char* exe_name = "cloudflared.exe";
            char sep = ';';
#else
            const char* exe_name = "cloudflared";
            char sep = ':';
#endif
            const char* path = getenv("PATH");
            while (path && *path && !cf[0]) {
                const char* e = strchr(path, sep);
                size_t l = e ? (size_t)(e - path) : strlen(path);
                char cand[1024];
                snprintf(cand, sizeof(cand), "%.*s/%s", (int)(l < 900 ? l : 900), path, exe_name);
                if (l && path_is(cand, S_IFREG)) snprintf(cf, sizeof(cf), "%s", cand);
                path = e ? e + 1 : NULL;
            }
        }
        if (!cf[0] || strchr(cf, '\'') || strchr(cf, '"')) {
            snprintf(err, errsz, "--share needs cloudflared (https://developers.cloudflare.com/cloudflare-one/connections/connect-networks/downloads/) on the PATH");
            sv_server_free(s);
            return NULL;
        }
        snprintf(s->share_host, sizeof(s->share_host), "%s%s", nm, strchr(nm, '.') ? "" : ".localhost");
        if (!strcmp(nm, "localhost")) snprintf(s->share_host, sizeof(s->share_host), "localhost");
        char cmd[1600];
#ifdef _WIN32
        snprintf(cmd, sizeof(cmd), "\"%s\" tunnel --no-autoupdate --url http://127.0.0.1:%d --http-host-header %s", cf, s->port, s->share_host);
#else
        snprintf(cmd, sizeof(cmd), "'%s' tunnel --no-autoupdate --url http://127.0.0.1:%d --http-host-header %s", cf, s->port, s->share_host);
#endif
        procs_ensure(s->psup, "share", "share", cmd, NULL, 0);
    }
#ifndef _WIN32
    sv_inner_register(s->port, inner_connect, s);      // ponte TLS e stream HTTP/2 in memoria (anche se HTTPS parte dopo)
    s->inner_registered = true;
#endif
    // la stessa porta su IPv6 (solo v6: il socket IPv4 resta com'è). Senza IPv6 nel sistema: niente, come prima
    if (!strcmp(s->cfg.bind_addr, "127.0.0.1") || !strcmp(s->cfg.bind_addr, "0.0.0.0")) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((unsigned short)s->port);
        if (!strcmp(s->cfg.bind_addr, "127.0.0.1")) a6.sin6_addr = in6addr_loopback;
        sock_t f6 = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (f6 != BAD_SOCK) {
            int on = 1;
            setsockopt(f6, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&on, sizeof(on));
#ifndef _WIN32
            setsockopt(f6, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
            if (bind(f6, (struct sockaddr*)&a6, sizeof(a6)) == 0 && listen(f6, 64) == 0) s->listen6_fd = f6;
            else sock_close(f6);
        }
    }
    if (cfg->mysql && !svc_mysql_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    reaper_start(s);
    return s;
}

int sv_server_mysql_port(const SvServer* s) { return s->mysql_fd != BAD_SOCK ? s->mysql_port : 0; }

int sv_server_mail_port(const SvServer* s) { return s->mail_fd != BAD_SOCK ? s->mail_port : 0; }
int sv_server_redis_port(const SvServer* s) { return s->redis_fd != BAD_SOCK ? s->redis_port : 0; }
void sv_server_share_url(SvServer* s, char* out, size_t n) {
    mx_lock(&s->svc_mx);
    snprintf(out, n, "%s", s->share_url);
    mx_unlock(&s->svc_mx);
}

int sv_server_mail_count(SvServer* s) { return s->mail ? mail_count(s->mail) : 0; }

int sv_server_https_port(const SvServer* s) { return s->https_fd != BAD_SOCK ? s->https_port : 0; }

const char* sv_server_tls_info(const SvServer* s) { return s->tls ? s->tls_info : ""; }

const char* sv_server_php(const SvServer* s) {
    if (!s->php) return "";
    if (!s->npv && !s->php_ver[0]) return fcgi_pool_describe(s->php);
    static _Thread_local char d[700];                     // "PHP 8.4: php-cgi ×4 (...); also 8.3 (running), 8.2"
    int n = snprintf(d, sizeof(d), "%s%s%s%s", s->php_ver[0] ? "PHP " : "", s->php_ver, s->php_ver[0] ? ": " : "", fcgi_pool_describe(s->php));
    for (int i = 0; i < s->npv && n > 0 && (size_t)n < sizeof(d); i++)
        n += snprintf(d + n, sizeof(d) - (size_t)n, "%s%s%s", i ? ", " : "; also ", s->pv[i].ver,
                      s->pv[i].pool ? " (running)" : s->pv[i].failed ? " (failed)" : "");
    return d;
}

const char* sv_server_api_prefix(const SvServer* s) { return s->api; }

int sv_server_port(const SvServer* s) { return s->port; }

void sv_server_stop(SvServer* s) { s->stop = 1; }

void sv_server_run(SvServer* s) {
    while (!s->stop) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s->listen_fd, &rd);
        sock_t top = s->listen_fd;
        // servizi accesi e spenti da altri thread: i loro socket si leggono qui, sotto svc_mx
        mx_lock(&s->svc_mx);
        for (int i = 0; i < s->n_to_close; i++) sock_close(s->to_close[i]);
        s->n_to_close = 0;
        sock_t mysql_fd = s->mysql_fd, mail_fd = s->mail_fd, https_fd = s->https_fd, myu_fd = s->mysql_unix_fd, l6_fd = s->listen6_fd;
        sock_t redis_fd = s->redis_fd;
        mx_unlock(&s->svc_mx);
        if (mysql_fd != BAD_SOCK) { FD_SET(mysql_fd, &rd); if (mysql_fd > top) top = mysql_fd; }
        if (myu_fd != BAD_SOCK) { FD_SET(myu_fd, &rd); if (myu_fd > top) top = myu_fd; }
        if (l6_fd != BAD_SOCK) { FD_SET(l6_fd, &rd); if (l6_fd > top) top = l6_fd; }
        if (mail_fd != BAD_SOCK) { FD_SET(mail_fd, &rd); if (mail_fd > top) top = mail_fd; }
        if (https_fd != BAD_SOCK) { FD_SET(https_fd, &rd); if (https_fd > top) top = https_fd; }
        if (redis_fd != BAD_SOCK) { FD_SET(redis_fd, &rd); if (redis_fd > top) top = redis_fd; }
        struct timeval tv = { 0, 200000 };           // si ricontrolla stop 5 volte al secondo
        int r = select((int)top + 1, &rd, NULL, NULL, &tv);
        // watchdog: una richiesta oltre timeout_ms viene interrotta (le SELECT si fermano subito,
        // le modifiche alla fine dello statement in corso)
        mx_lock(&s->conn_mx);
        if (s->cfg.timeout_ms > 0 && s->exec_since > 0 && !s->timed_out && now_ms() - s->exec_since > s->cfg.timeout_ms) {
            s->timed_out = true;
            db_request_cancel();
        }
        mx_unlock(&s->conn_mx);
        db_sync_tick();                              // synchronous = NORMAL: le scritture in autocommit su disco entro 100 ms
        audit_sync_tick(s);
        php_cfg_reap(s);                             // P4.24: pool dei segvault.json fermi da troppo
        procs_tick(s->psup);                         // P4.10: uscita dei processi, riavvii
        if (r <= 0) continue;
        struct sockaddr_storage peer;
        socklen_t pl = sizeof(peer);
        bool is_myu = myu_fd != BAD_SOCK && FD_ISSET(myu_fd, &rd);
        bool is_mysql = is_myu || (mysql_fd != BAD_SOCK && FD_ISSET(mysql_fd, &rd));
        bool is_smtp = !is_mysql && mail_fd != BAD_SOCK && FD_ISSET(mail_fd, &rd);
        bool is_tls = !is_mysql && !is_smtp && https_fd != BAD_SOCK && FD_ISSET(https_fd, &rd);
        bool is_redis = !is_mysql && !is_smtp && !is_tls && redis_fd != BAD_SOCK && FD_ISSET(redis_fd, &rd);
        bool is_v6 = !is_mysql && !is_smtp && !is_tls && !is_redis && l6_fd != BAD_SOCK && FD_ISSET(l6_fd, &rd);
        sock_t fd = accept(is_myu ? myu_fd : is_mysql ? mysql_fd : is_smtp ? mail_fd : is_tls ? https_fd : is_redis ? redis_fd : is_v6 ? l6_fd : s->listen_fd,
                           (struct sockaddr*)&peer, &pl);
        if (fd == BAD_SOCK) continue;
#ifndef _WIN32
        fcntl(fd, F_SETFD, FD_CLOEXEC);              // come i socket in ascolto: mai ereditato da un figlio (P2.10)
#endif
        int one = 1;
        if (!is_myu) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
        // indirizzo remoto: i client non locali hanno al massimo MAX_PER_ADDR connessioni (uno solo non occupa
        // tutti i posti); 127.0.0.0/8, ::1 e il socket Unix no (browser, PHP e strumenti locali)
        uint64_t akey = 0;
        if (!is_myu) {
            const uint8_t* ab = NULL;
            size_t al = 0;
            if (peer.ss_family == AF_INET6) {
                const struct sockaddr_in6* p6 = (const struct sockaddr_in6*)&peer;
                static const uint8_t loop6[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
                static const uint8_t v4map[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
                ab = (const uint8_t*)&p6->sin6_addr; al = 16;
                if (!memcmp(ab, loop6, 16) || (!memcmp(ab, v4map, 12) && ab[12] == 127)) ab = NULL;
            } else if (peer.ss_family == AF_INET) {
                const struct sockaddr_in* p4 = (const struct sockaddr_in*)&peer;
                ab = (const uint8_t*)&p4->sin_addr.s_addr; al = 4;
                if (ab[0] == 127) ab = NULL;
            }
            if (ab) { akey = 1469598103934665603ull; for (size_t i = 0; i < al; i++) akey = (akey ^ ab[i]) * 1099511628211ull; akey |= 1; }
        }
        int slot = take_slot(s, is_mysql ? CK_MYSQL : is_smtp ? CK_SMTP : is_tls ? CK_TLS : is_redis ? CK_REDIS : CK_HTTP, akey);
        mx_lock(&s->conn_mx);
        if (slot >= 0) {
            s->conns[slot] = fd; s->conn_kind[slot] = is_mysql ? CK_MYSQL : is_smtp ? CK_SMTP : is_tls ? CK_TLS : is_redis ? CK_REDIS : CK_HTTP; s->active++;
            if (s->conn_addr) s->conn_addr[slot] = akey;
            atomic_store(&s->conn_idle[slot], 0);
        }
        mx_unlock(&s->conn_mx);
        if (slot < 0 && is_tls) { sock_close(fd); continue; }
        if (slot < 0 && is_redis) { send_all(fd, "-ERR max number of clients reached\r\n", 36); sock_close(fd); continue; }
        if (slot < 0 && is_smtp) {
            send_all(fd, "421 4.3.2 Too many connections\r\n", 33);
            sock_close(fd);
            continue;
        }
        if (slot < 0 && is_mysql) {
            MwOut o = {0};
            mw_err(&o, 1040, "08004", "Too many connections");
            if (!o.oom) send_all(fd, (const char*)o.p, o.n);
            free(o.p);
            sock_close(fd);
            continue;
        }
        if (slot < 0) {
            Response rs = { .close = true };
            json_error(&rs, 503, "too many connections");
            set_timeout(fd, 1000);
            send_response(s, fd, NULL, &rs);
            free(rs.body.data);
            sock_close(fd);
            continue;
        }
        Conn* c = malloc(sizeof(Conn));
        if (c) {
            c->s = s; c->fd = fd; c->slot = slot; c->mysql = is_mysql; c->smtp = is_smtp; c->tls = is_tls; c->https = false; c->mytls = NULL;
            c->redis = is_redis;
            c->unix_sock = is_myu;
            if (is_myu) { snprintf(c->client, sizeof(c->client), "127.0.0.1"); c->client_port = 0; }   // socket Unix: locale
            else if (peer.ss_family == AF_INET6) {
                const struct sockaddr_in6* p6 = (const struct sockaddr_in6*)&peer;
                if (!inet_ntop(AF_INET6, &p6->sin6_addr, c->client, sizeof(c->client))) snprintf(c->client, sizeof(c->client), "::");
                c->client_port = ntohs(p6->sin6_port);
            } else {
                const struct sockaddr_in* p4 = (const struct sockaddr_in*)&peer;
                const unsigned char* ip = (const unsigned char*)&p4->sin_addr.s_addr;
                snprintf(c->client, sizeof(c->client), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
                c->client_port = ntohs(p4->sin_port);
            }
        }
        if (!c || !spawn(c)) {
            mx_lock(&s->conn_mx);
            s->conns[slot] = BAD_SOCK;
            s->active--;
            mx_unlock(&s->conn_mx);
            sock_close(fd);
            free(c);
        }
    }
}

void sv_server_free(SvServer* s) {
    if (!s) return;
    procs_free(s->psup);                                  // P4.10: i processi dei siti (con i loro figli), finché il registro c'è
    s->psup = NULL;
    if (!s) return;
    if (s->bk_protected) {
        if (s->static_dir) db_backup_protect(s->static_dir, false);
        for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) db_backup_protect(s->sites[i].dir, false);
    }
    for (int i = 0; i < QCURSORS; i++) if (s->cursors[i].r) qcursor_drop(&s->cursors[i]);
    s->stop = 1;
    reaper_join(s);
    if (s->listen_fd != BAD_SOCK) sock_close(s->listen_fd);
    if (s->listen6_fd != BAD_SOCK) sock_close(s->listen6_fd);
    if (s->mysql_unix_fd != BAD_SOCK) { sock_close(s->mysql_unix_fd); if (s->cfg.mysql_socket) unlink(s->cfg.mysql_socket); }
    if (s->mysql_fd != BAD_SOCK) sock_close(s->mysql_fd);
    if (s->mail_fd != BAD_SOCK) sock_close(s->mail_fd);
    if (s->redis_fd != BAD_SOCK) sock_close(s->redis_fd);
    if (s->https_fd != BAD_SOCK) sock_close(s->https_fd);
    for (int i = 0; i < s->n_to_close; i++) sock_close(s->to_close[i]);
    if (s->inner_registered) { sv_inner_unregister(s->port); s->inner_registered = false; }   // nessuna nuova
    // le connessioni aperte vengono interrotte; si aspetta che i thread finiscano
    for (int tries = 0; s->conns; tries++) {
        mx_lock(&s->conn_mx);
        int active = s->active;
        if (tries == 0)
            for (int i = 0; i < s->nslots; i++)
                if (s->conns[i] != BAD_SOCK) shutdown(s->conns[i], 2);   // SHUT_RDWR / SD_BOTH
        mx_unlock(&s->conn_mx);
        if (active == 0) break;
        if (tries == 500 && !s->cfg.quiet) fprintf(stderr, "[segvault-server] waiting for %d connection(s) to finish...\n", active);
        // un thread fermo in uno statement lungo: dopo 30 s non si libera ciò che usa ancora. Il motore resta
        // coerente: db_shutdown aspetta lo statement, tiene il log se una transazione è aperta (il prossimo
        // avvio la annulla) e da lì in poi ogni chiamata al motore risponde con un errore
        if (tries > 3000) return;
        sleep_ms(10);
    }
#ifndef _WIN32
    inner_pool_stop(s);
#endif
    for (int i = 0; i < SV_MAX_SESSIONS; i++)            // le transazioni rimaste aperte si annullano
        if (s->sess[i].db) { db_session_end(s->sess[i].db); s->sess[i].db = NULL; }
    mx_destroy(&s->conn_mx);
    mx_destroy(&s->exec_mx);
    mx_destroy(&s->svc_mx);
    free(s->conns);
    free(s->token);
    if (s->root_pw) { memset(s->root_pw, 0, strlen(s->root_pw)); free(s->root_pw); }
    free(s->cors);
    free(s->default_db);
    free(s->static_dir);
    free(s->doc_root);
    for (int i = 0; i < s->n_sites; i++) { free(s->sites[i].dir); free(s->sites[i].proc); }
    free(s->sites);
    for (int i = 0; i < s->n_proc_roots; i++) free(s->proc_roots[i]);
    for (int i = 0; i < PHP_REFS; i++) if (s->php_refs[i].pool) fcgi_pool_free(s->php_refs[i].pool);   // s->php e le altre versioni
    for (int i = 0; i < s->npv; i++) free(s->pv[i].path);
    free(s->php_cgi_path);
    free(s->php_fcgi_addr);
    free(s->mail_dir);
    free(s->mail_relay);
    free(s->mail_relay_ca);
    for (int k = 0; k < PHP_CFG; k++) free(s->pcfg[k].key);
    free(s->cert_dir);
    free(s->self_exe_path);
    free(s->conn_kind);
    free(s->conn_addr);
    free((void*)s->conn_idle);
    free(s->procs);
    mail_store_free(s->mail);
    resp_store_free(s->redis);                           // P4.11 (le connessioni sono già finite)
    tls_free(s->tls);
    if (s->audit) fclose(s->audit);
    free(s);
#ifdef _WIN32
    WSACleanup();
#endif
}

void sv_server_stats(SvServer* s, SvStats* out) {
    mx_lock(&s->conn_mx);
    out->requests    = s->n_requests;
    out->errors      = s->n_errors;
    out->rows_sent   = s->n_rows;
    out->connections = s->active;
    out->busy        = s->exec_since > 0;
    out->uptime_s    = (now_ms() - s->started_ms) / 1000.0;
    mx_unlock(&s->conn_mx);
}

int sv_server_series(SvServer* s, SvBucket* out, int n) {
    if (n > SV_SERIES_MAX) n = SV_SERIES_MAX;
    mx_lock(&s->conn_mx);
    long long now = (long long)((now_ms() - s->started_ms) / 1000.0);
    for (int i = 0; i < n; i++) {
        long long sec = now - (n - 1) + i;
        out[i] = (SvBucket){ .sec = sec };
        if (sec < 0) continue;
        const SvBucket* b = &s->series[sec % SV_SERIES_MAX];
        if (b->sec == sec) out[i] = *b;
    }
    mx_unlock(&s->conn_mx);
    return n;
}

int sv_server_recent(SvServer* s, SvLogEntry* out, int max) {
    mx_lock(&s->conn_mx);
    int n = 0;
    for (long long q = s->n_requests; q >= 1 && n < max && n < SV_LOG_MAX; q--)
        out[n++] = s->log[(q - 1) % SV_LOG_MAX];
    mx_unlock(&s->conn_mx);
    return n;
}

bool sv_random_token(char* out, int bytes) {
    unsigned char raw[64];
    if (bytes <= 0 || bytes > (int)sizeof(raw)) return false;
#ifdef _WIN32
    for (int i = 0; i < bytes; i += 4) {
        unsigned int v;
        if (rand_s(&v) != 0) return false;
        for (int k = 0; k < 4 && i + k < bytes; k++) raw[i + k] = (unsigned char)(v >> (8 * k));
    }
#else
    FILE* f = fopen("/dev/urandom", "rb" SV_FE);
    if (!f) return false;
    size_t got = fread(raw, 1, (size_t)bytes, f);
    fclose(f);
    if (got != (size_t)bytes) return false;
#endif
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < bytes; i++) { out[2 * i] = hex[raw[i] >> 4]; out[2 * i + 1] = hex[raw[i] & 15]; }
    out[2 * bytes] = '\0';
    return true;
}

#ifdef _WIN32
int sv_win_private(const char* path, int is_dir);      // src/platform/win_acl.c
#endif
bool sv_root_password(const char* data_dir, bool create, char* out, size_t n, bool* created) {
    if (created) *created = false;
    if (!data_dir || !out || n < 21) return false;
    char path[1200];
    snprintf(path, sizeof(path), "%s/root-password", data_dir);
    FILE* f = fopen(path, "rb" SV_FE);
    if (f) {
        char buf[256];
        size_t l = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[l] = '\0';
        while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r' || buf[l - 1] == ' ')) buf[--l] = '\0';
        if (!l || l >= n) return false;
        memcpy(out, buf, l + 1);
        memset(buf, 0, sizeof(buf));
        return true;
    }
    if (!create) return false;
    char pw[24];
    if (!sv_random_token(pw, 10)) return false;           // 20 cifre esadecimali: 80 bit
#ifdef _WIN32
    f = fopen(path, "wb");
    if (!f) return false;
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);   // solo il proprietario, mai sovrascritto
    f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f) { if (fd >= 0) close(fd); return false; }
#endif
    bool ok = fprintf(f, "%s\n", pw) > 0;
    ok = fclose(f) == 0 && ok;
#ifdef _WIN32
    if (ok) sv_win_private(path, 0);
#endif
    if (!ok) { remove(path); return false; }
    snprintf(out, n, "%s", pw);
    if (created) *created = true;
    return true;
}

bool sv_local_ip(char* out, size_t n) {
    // l'indirizzo con cui questa macchina esce in rete: un socket UDP "connesso" non invia nulla
    sock_t fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd == BAD_SOCK) return false;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    a.sin_addr.s_addr = inet_addr("192.0.2.1");          // TEST-NET: mai raggiunto davvero
    bool ok = connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0;
    socklen_t al = sizeof(a);
    if (ok) ok = getsockname(fd, (struct sockaddr*)&a, &al) == 0 && a.sin_addr.s_addr != 0;
    sock_close(fd);
    if (ok) {
        const unsigned char* ip = (const unsigned char*)&a.sin_addr.s_addr;
        snprintf(out, n, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    }
    return ok;
}
