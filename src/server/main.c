/*
SCOPO: segvault-server — il motore SegVault come servizio HTTP/JSON, senza GUI.
       Uso: segvault-server [opzioni] [cartella-dati]      (vedi --help e docs/API.md)
*/
#include "server.h"
#include "fastcgi.h"
#include "mail.h"
#include "tls.h"
#include "service.h"
#include "replica.h"
#include "../bridge/db_api.h"
#include "../app/sql_import.h"
#include "../app/sql_dump.h"
#include "../../include/common.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
  #include <direct.h>
  #include <windows.h>
#else
  #include <dirent.h>
  #include <pthread.h>
  #include <unistd.h>
#endif

static SvServer* g_server;

// ── backup pianificati: <dir>/segvault-AAAAMMGG-HHMMSS ogni N minuti, si tengono gli ultimi K ──
static const char* g_bk_dir;
static int g_bk_every, g_bk_keep = 7;
static volatile int g_bk_stop;

static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static bool is_backup_name(const char* n) {
    if (strncmp(n, "segvault-", 9) || strlen(n) != 24 || n[17] != '-') return false;
    for (int i = 9; i < 24; i++) if (i != 17 && (n[i] < '0' || n[i] > '9')) return false;
    return true;
}

static void remove_backup(const char* path) {
    static const char* const F[] = { "segvault.db", "segvault.cat", "segvault.free", "users.dat", "segvault.wal", "sequences.txt" };
    char f[800];
    for (int i = 0; i < 6; i++) { snprintf(f, sizeof(f), "%.700s/%s", path, F[i]); remove(f); }
#ifdef _WIN32
    _rmdir(path);
#else
    rmdir(path);
#endif
}

// tiene solo gli ultimi g_bk_keep backup (i nomi in ordine alfabetico sono in ordine di tempo)
static void prune_backups(void) {
    char* names[1024];
    int n = 0;
#ifdef _WIN32
    char pat[700];
    snprintf(pat, sizeof(pat), "%.600s\\segvault-*", g_bk_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (n < 1024 && is_backup_name(fd.cFileName)) names[n++] = strdup(fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR* d = opendir(g_bk_dir);
    struct dirent* e;
    while (d && (e = readdir(d))) if (n < 1024 && is_backup_name(e->d_name)) names[n++] = strdup(e->d_name);
    if (d) closedir(d);
#endif
    qsort(names, (size_t)n, sizeof(char*), cmp_str);
    for (int i = 0; i < n; i++) {
        if (i < n - g_bk_keep && names[i]) {
            char p[800];
            snprintf(p, sizeof(p), "%.600s/%s", g_bk_dir, names[i]);
            remove_backup(p);
        }
        free(names[i]);
    }
}

static bool backup_now(void) {
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char path[800], err[600];
    snprintf(path, sizeof(path), "%.600s/segvault-%04d%02d%02d-%02d%02d%02d", g_bk_dir,
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    if (!db_backup(path, err, sizeof(err))) { fprintf(stderr, "backup failed (retrying in a minute): %s\n", err); return false; }
    printf("backup written: %s\n", path);
    fflush(stdout);
    prune_backups();
    return true;
}

#ifdef _WIN32
static DWORD WINAPI backup_thread(LPVOID arg) {
#else
static void* backup_thread(void* arg) {
#endif
    (void)arg;
    int wait = g_bk_every * 60;
    while (!g_bk_stop) {
        for (int i = 0; i < wait && !g_bk_stop; i++) {
#ifdef _WIN32
            Sleep(1000);
#else
            sleep(1);
#endif
        }
        if (g_bk_stop) break;
        wait = backup_now() ? g_bk_every * 60 : 60;     // una transazione aperta: si riprova presto
    }
    return 0;
}

static void on_signal(int sig) {
    (void)sig;
    if (g_server) sv_server_stop(g_server);   // solo un flag: sicuro in un gestore di segnale
}

// --import FILE (P4.6): script o dump eseguito in streaming, avanzamento su stderr, poi chiusura
static void import_progress(void* ud, const SqlImportProgress* p) {
    double* last = ud;
    double mb = (double)p->bytes_done / 1048576.0, tot = (double)p->bytes_total / 1048576.0;
    if (p->seconds - *last < 1.0 && p->bytes_done < p->bytes_total) return;
    *last = p->seconds;
    fprintf(stderr, "import: %.0f / %.0f MB (%.0f%%), %lld statements, %.1f MB/s\n", mb, tot,
            tot > 0 ? mb * 100.0 / tot : 100.0, p->statements, p->seconds > 0 ? mb / p->seconds : 0.0);
}
#define IMPORT_MAX_ERRORS 100
static void import_error(void* ud, const char* msg) {
    long long* n = ud;
    if (++*n <= IMPORT_MAX_ERRORS) fprintf(stderr, "import: %s\n", msg);
}
static int run_import(const char* path, const char* db, bool force, long long from) {
    double last = -10;
    long long shown = 0;
    SqlImportOptions o;
    memset(&o, 0, sizeof(o));
    o.database = db;
    o.force = force;
    o.start_statement = from;
    o.progress = import_progress;
    o.ud = &last;
    o.on_error = import_error;
    o.error_ud = &shown;
    SqlImportProgress p;
    bool ok = sql_import_file(path, &o, &p);
    if (shown > IMPORT_MAX_ERRORS) fprintf(stderr, "import: ... %lld more errors\n", shown - IMPORT_MAX_ERRORS);
    else if (!shown && p.error[0]) fprintf(stderr, "import: %s\n", p.error);   // errori fuori dagli statement (memoria, file)
    fprintf(stderr, "import %s: %lld statements%s, %lld rows, %lld errors, %lld skipped, %.1f s\n", ok ? "done" : "stopped",
            p.statements, p.mysql_dump ? " (MySQL dump)" : "", p.rows, p.errors, p.skipped, p.seconds);
    if (p.resumed) fprintf(stderr, "import: %lld statements before %lld not run again (USE / SET applied)\n", p.resumed, from);
    if (!ok && p.resume_at > 0 && !p.cancelled)
        fprintf(stderr, "import: the statements before %lld are saved; after fixing the cause, resume with\n"
                        "        --import %s --from-statement %lld\n", p.resume_at, path, p.resume_at);
    db_shutdown();
    return ok ? 0 : 1;
}

static void usage(const char* argv0) {
    printf("SegVault %s - HTTP/JSON server\n\n"
           "Usage: %s [options] [data-directory]   (default data directory: ./data)\n\n"
           "  -p, --port N          TCP port (default 8484; 0 = any free port)\n"
           "  -b, --bind ADDR       IPv4 address to listen on (default 127.0.0.1 = this machine only)\n"
           "  -t, --token TOKEN     require \"Authorization: Bearer TOKEN\" on /api (or env SEGVAULT_TOKEN,\n"
           "                        or a file named by SEGVAULT_TOKEN_FILE); \"auto\" generates one and prints it\n"
           "  -d, --database NAME   database used when a request does not name one\n"
           "      --cors ORIGIN     allow browser calls from ORIGIN (e.g. http://localhost:5173, or *)\n"
           "      --cache-size MB   page cache (default: 1/8 of the RAM, 4-512 MB)\n"
           "      --synchronous M   when commits reach the disk: FULL (every write, also autocommit),\n"
           "                        NORMAL (default: COMMIT at once, autocommit within 100 ms), OFF (checkpoints)\n"
           "      --users           require a user and password (Authorization: Basic); each query\n"
           "                        runs with that user's privileges (CREATE USER / GRANT in SQL)\n"
           "      --static DIR      also serve the files in DIR (a web site, like XAMPP's htdocs) outside /api\n"
           "      --php PATH|auto   run the .php files of --static DIR with php-cgi (auto: php/ next to\n"
           "                        segvault-server, the PATH, the usual folders)\n"
           "      --php-fcgi ADDR   run them with a PHP FastCGI server already started (php-fpm):\n"
           "                        host:port or unix:/run/php/php-fpm.sock\n"
           "      --php-workers N   php-cgi processes, i.e. PHP requests at the same time (default 4)\n"
           "      --api-prefix P    where the HTTP API lives (default /api/v1; none = HTTP API off).\n"
           "                        With PHP, paths under it that are not API paths go to the site\n"
           "      --max-body MB     largest request body, also PHP's post_max_size / upload_max_filesize (default 128)\n"
           "      --max-header-size KB  largest request header block (default 64; larger: 431)\n"
           "      --max-per-address N   connections at once from one non-local address (default 32)\n"
           "      --max-connections N   MySQL connections at once, @@max_connections (default 151)\n"
           "      --max-http-connections N  HTTP/HTTPS connections at once (default 64, 256 with HTTPS);\n"
           "                            when full, the oldest idle keep-alive connection is closed\n"
           "      --timeout S       stop a request that runs longer than S seconds (default 30, 0 = never)\n"
           "      --no-auth         allow listening on a non-local address without a token\n"
           "      --index-memory MB in-memory indexes above this go to disk at the next checkpoint (default: half\n"
           "                        the page cache, at least 64 MB)\n"
           "      --open            no root password: any name logs in as root from this computer (a new data\n"
           "                        directory otherwise gets one in DATA_DIR/root-password; the same OS user\n"
           "                        still logs in without it over the Unix socket and, on Linux, local TCP)\n"
           "                        SEGVAULT_ROOT_PASSWORD (or SEGVAULT_ROOT_PASSWORD_FILE) sets it instead,\n"
           "                        and lets the server listen on the network (containers)\n"
           "      --mysql-socket P  MySQL also on the Unix socket P (default: DATA_DIR/mysql.sock; PHP's\n"
           "                        mysqli('localhost') and PDO use it)\n"
           "      --mysql-port N    also speak the MySQL protocol on port N (3306 is MySQL's): PHP mysqli / PDO,\n"
           "                        JDBC, Python and the mysql client connect unchanged (users: CREATE USER)\n"
           "      --audit FILE      append every statement that changes data or schema to FILE\n"
           "                        (time, client, user, database, result, SQL)\n"
           "      --slow-log FILE   append queries slower than --long-query-time to FILE, in MySQL's slow\n"
           "                        query log format (mysqldumpslow, pt-query-digest read it)\n"
           "      --long-query-time SEC  what counts as slow (default 1, 0 = every query;\n"
           "                        also SHOW STATUS Slow_queries)\n"
           "      --backup-dir DIR  write a backup of all data to DIR/segvault-DATE-TIME (see --backup-every)\n"
           "      --backup-every M  minutes between backups (default 60 when --backup-dir is given)\n"
           "      --backup-keep N   keep only the last N backups (default 7)\n"
           "      --verify-backup DIR  check a backup on a copy (CHECK TABLE of every table) and exit:\n"
           "                        0 = intact, 1 = problems found, 2 = it cannot be opened\n"
           "      --site NAME=TARGET  a site at http://NAME.localhost:PORT (and NAME.test): TARGET is a folder\n"
           "                        or a dev server to proxy to (http://127.0.0.1:5173, WebSockets included).\n"
           "                        Every folder inside --static is a site too (www/blog -> blog.localhost,\n"
           "                        www/blog/public as the root when the folder has no index: Laravel, Symfony)\n"
           "      --no-auto-sites   do not turn the folders of --static into sites\n"
           "      --php-version V=PATH  one more PHP version next to --php (repeatable; found by itself: php/8.3/\n"
           "                        next to segvault-server, php-cgi8.3 on the PATH). A site runs the version named\n"
           "                        in its .php-version file (or .tool-versions, or the one of --site-php)\n"
           "      --site-php NAME=V PHP version of the site NAME given with --site (e.g. --site-php shop=8.3)\n"
           "      --site-proc NAME=CMD  keep CMD running with the site NAME given with --site (e.g. --site app=5173\n"
           "                        --site-proc app=\"npm run dev\"): restarted if it exits, stopped with the server\n"
           "      --share NAME      put the site NAME (or localhost) on the Internet with a cloudflared quick tunnel,\n"
           "                        for webhooks and phones: only the site, the API and the admin pages answer 403\n"
           "      --allow-procs     also run the \"procs\" listed in the segvault.json of a project, on its first\n"
           "                        request (off by default: a folder copied from others must not start programs)\n"
           "      --mail-port P     catch outgoing email: an SMTP server on port P (e.g. 1025) keeps every message\n"
           "                        instead of delivering it; read them at http://" SV_ADMIN_HOST ":PORT/.segvault/mail/\n"
           "                        (PHP mail() is routed there automatically)\n"
           "      --mail-dir DIR    where caught messages are kept (default DATA/mail)\n"
           "      --redis-port P    a Redis-compatible cache on 127.0.0.1:P (6379 is Redis's): Laravel / Symfony cache\n"
           "                        and sessions, WordPress object cache. In memory, no Lua scripts (EVAL)\n"
           "      --redis-max-mb N  memory for its data (default 256): beyond, writes are refused (OOM)\n"
           "      --mail-max-mb N   space kept for caught messages; the oldest go first (default 512)\n"
           "      --mail-relay URL  a real SMTP server for the Release button of the mail page:\n"
           "                        smtp://user:password@host:587 (STARTTLS), smtps://...:465, smtp+plain://host:25\n"
           "                        (better: leave the password out and put it in SEGVAULT_MAIL_RELAY_PASSWORD;\n"
           "                        other users of the computer can read the command line)\n"
           "      --mail-relay-ca F verify the relay with the CA certificates in file F only\n"
           "      --https-port P    HTTPS too (e.g. 8443), with certificates from a local authority (DATA/certs/ca.crt)\n"
           "                        made for each site name: https://NAME.localhost:P\n"
           "      --trust-ca        add the local authority to the trusted ones (browsers, and the system if root), then exit\n"
           "      --renew-ca        replace the local authority with one limited to local names, then exit\n"
           "      --cert-dir DIR    where the local authority is kept (default DATA/certs)\n"
           "      --no-http2        HTTPS with HTTP/1.1 only\n"
           "      --install-service start this server (with the same options) when you log in: systemd user\n"
           "                        service on Linux, LaunchAgent on macOS, Run key on Windows; no admin rights\n"
           "      --uninstall-service  remove it\n"
           "      --no-dir-listing  404 instead of a file list for folders without an index\n"
           "      --cgi             run CGI programs of the site (.cgi, .pl, .py, .rb: Perl, Python, Ruby), as mod_cgi\n"
           "      --no-htaccess     ignore .htaccess files (by default their mod_rewrite rules, Require all denied\n"
           "                        and Options -Indexes apply, as in Apache)\n"
           "      --import FILE     run an SQL script or a MySQL / MariaDB / phpMyAdmin dump into the data directory\n"
           "                        and exit (streamed: any size, constant memory; -d DB = target database,\n"
           "                        --force = continue after errors, --from-statement N = resume at statement N, as\n"
           "                        numbered in the error). Also .sql.gz (gzip). The server must not be running on it\n"
           "      --dump DB FILE    write an SQL dump of database DB (structure, data, foreign keys, views, triggers,\n"
           "                        routines) to FILE and exit; streamed, constant memory\n"
           "      --replica-of HOST[:PORT]  follow the binlog of a MySQL / MariaDB / SegVault source (port 3306)\n"
           "                        and apply its changes here; password in SEGVAULT_REPLICA_PASSWORD(_FILE),\n"
           "                        position kept in DATA_DIR/replica.pos (see docs/replication.md)\n"
           "      --replica-user U  user on the source (root)\n"
           "      --replica-from FILE:POS  first binlog position, when there is no replica.pos yet\n"
           "  -q, --quiet           do not log requests\n"
           "  -h, --help            this help\n\n"
           "API: GET /api/v1/health, GET /api/v1/status, POST /api/v1/query,\n"
           "     GET /api/v1/databases[/DB/tables[/TABLE]]   (see docs/API.md)\n",
           SV_VERSION_STR, argv0);
}

// opzioni e stato dell'avvio, condivisi dalle fasi di main (CR-M6: prima 380 righe in main). Statico in main: gli
// elenchi dei siti e delle versioni di PHP (~180 KB) non stanno sullo stack
typedef struct {
    SvServerConfig cfg;
    SvSite         sites[64];
    char           site_buf[64][1200];
    char           auto_token[65];
    const char*    data_dir;
    bool           no_auth, open_root;                // --open: modalità aperta anche su una cartella dei dati nuova (P4.21)
    char           root_pw[64];
    const char*    sync_mode, *php_arg;
    SvPhpVersion   php_vers[16];                      // P4.7
    FcgiPhpVersion php_found[16];
    char           php_ver_buf[16][1100];
    char           site_php_buf[64][160];
    int            n_site_php;
    char           site_proc_buf[64][1100];           // P4.10: --site-proc NOME=COMANDO
    int            n_site_proc;
    bool           trust_ca, renew_ca, background;
    char           php_path[1024];
    const char*    import_path, *dump_db, *dump_path;
    bool           import_force;
    long long      import_from;
    bool           root_created;                      // password di root appena creata (si mostra una volta)
    bool           root_env;                          // PD6: password di root da SEGVAULT_ROOT_PASSWORD(_FILE)
    char           token_env[256];
    const char*    replica_of, *replica_user, *replica_from;   // PD1
    char           replica_pw[256];
} MainOpts;

// PD6: un secret da NAME o dal file in NAME_FILE (secret di Docker / Kubernetes); 1 c'è, 0 no, -1 illeggibile
static int env_secret(const char* name, char* out, size_t n) {
    const char* v = getenv(name);
    if (v && v[0]) { if (strlen(v) >= n) return -1; snprintf(out, n, "%s", v); return 1; }
    char fn[64];
    snprintf(fn, sizeof(fn), "%s_FILE", name);
    const char* p = getenv(fn);
    if (!p || !p[0]) return 0;
    FILE* f = fopen(p, "rb" SV_FE);
    if (!f) return -1;
    size_t l = fread(out, 1, n - 1, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    out[l] = '\0';
    while (l && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = '\0';
    return l && !more ? 1 : -1;
}


// PD1: --replica-of HOST[:PORT] ([v6]:PORT) e --replica-from FILE:POS
static Replica* start_replica(MainOpts* o, char* err, size_t errn) {
    char host[256], file[256] = "";
    const char* h = o->replica_of, *c;
    int port = 3306;
    size_t hl;
    if (h[0] == '[' && (c = strchr(h, ']'))) { hl = (size_t)(c - h - 1); h++; c = c[1] == ':' ? c + 1 : NULL; }
    else { c = strrchr(h, ':'); if (c && strchr(h, ':') != c) c = NULL; hl = c ? (size_t)(c - h) : strlen(h); }
    if (c && ((port = atoi(c + 1)) < 1 || port > 65535)) { snprintf(err, errn, "--replica-of: bad port in %s", o->replica_of); return NULL; }
    if (!hl || hl >= sizeof(host)) { snprintf(err, errn, "--replica-of: bad host in %s", o->replica_of); return NULL; }
    memcpy(host, h, hl);
    host[hl] = '\0';
    unsigned long long pos = 0;
    if (o->replica_from) {
        const char* p = strrchr(o->replica_from, ':');
        char* end;
        size_t fl = p ? (size_t)(p - o->replica_from) : 0;
        if (p) pos = strtoull(p + 1, &end, 10);
        if (!p || !fl || fl >= sizeof(file) || *end || pos < 4) {
            snprintf(err, errn, "--replica-from: expected FILE:POS (as SHOW MASTER STATUS shows them), got %s", o->replica_from);
            return NULL;
        }
        memcpy(file, o->replica_from, fl);
        file[fl] = '\0';
    }
    ReplicaConfig rc = { host, port, o->replica_user, o->replica_pw, o->data_dir, file[0] ? file : NULL, pos };
    return replica_start(g_server, &rc, err, errn);
}

// opzioni della riga di comando in o; -1 = si prosegue, altrimenti il codice di uscita (--help, errore, servizio)
static int parse_args(MainOpts* o, int argc, char** argv) {
    // servizio dell'utente: stessa riga di comando, senza questa opzione
    for (int i = 1; i < argc; i++) {
        char out[8000];
        if (!strcmp(argv[i], "--install-service")) {
            int r = sv_service_install(argc - 1, argv + 1, out, sizeof(out));
            fputs(out, r ? stderr : stdout);
            return r;
        }
        if (!strcmp(argv[i], "--uninstall-service")) {
            int r = sv_service_uninstall(out, sizeof(out));
            fputs(out, stdout);
            return r;
        }
    }
    int te = env_secret("SEGVAULT_TOKEN", o->token_env, sizeof(o->token_env));
    int re = env_secret("SEGVAULT_ROOT_PASSWORD", o->root_pw, sizeof(o->root_pw));
    int pe = env_secret("SEGVAULT_REPLICA_PASSWORD", o->replica_pw, sizeof(o->replica_pw));
    if (te < 0 || re < 0 || pe < 0) {        // mai ripiegare in silenzio sulla modalità aperta
        fprintf(stderr, "cannot read %s (or its _FILE), or it is too long\n",
                te < 0 ? "SEGVAULT_TOKEN" : re < 0 ? "SEGVAULT_ROOT_PASSWORD" : "SEGVAULT_REPLICA_PASSWORD");
        return 2;
    }
    if (te) o->cfg.token = o->token_env;
    o->root_env = re == 1;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        bool has_next = i + 1 < argc;
        #define ARG(s, l) ((!strcmp(a, s) || !strcmp(a, l)) && has_next)
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else if (ARG("-p", "--port"))     o->cfg.port = atoi(argv[++i]);
        else if (ARG("-b", "--bind"))     o->cfg.bind_addr = argv[++i];
        else if (ARG("-t", "--token"))    o->cfg.token = argv[++i];
        else if (ARG("-d", "--database")) o->cfg.default_db = argv[++i];
        else if (ARG("--cors", "--cors")) o->cfg.cors_origin = argv[++i];
        else if (ARG("--static", "--static")) o->cfg.static_dir = argv[++i];
        else if (ARG("--php", "--php")) o->php_arg = argv[++i];
        else if (ARG("--php-fcgi", "--php-fcgi")) o->cfg.php_fcgi = argv[++i];
        else if (ARG("--php-workers", "--php-workers")) o->cfg.php_workers = atoi(argv[++i]);
        else if (ARG("--api-prefix", "--api-prefix")) o->cfg.api_prefix = argv[++i];
        else if (ARG("--max-body", "--max-body")) o->cfg.max_body = (size_t)atoi(argv[++i]) << 20;
        else if (ARG("--max-header-size", "--max-header-size")) o->cfg.max_header = (size_t)atoi(argv[++i]) << 10;
        else if (ARG("--max-per-address", "--max-per-address")) o->cfg.max_per_addr = atoi(argv[++i]);
        else if (ARG("--max-connections", "--max-connections")) o->cfg.max_mysql = atoi(argv[++i]);
        else if (ARG("--max-http-connections", "--max-http-connections")) o->cfg.max_clients = atoi(argv[++i]);
        else if (ARG("--timeout", "--timeout")) o->cfg.timeout_ms = atoi(argv[++i]) * 1000;
        else if (!strcmp(a, "--no-auth")) o->no_auth = true;
        else if (!strcmp(a, "--open")) o->open_root = true;
        else if (!strcmp(a, "--users")) o->cfg.require_login = true;
        else if (ARG("--synchronous", "--synchronous")) o->sync_mode = argv[++i];
        else if (ARG("--cache-size", "--cache-size")) db_set_cache_size(atol(argv[++i]));
        else if (ARG("--index-memory", "--index-memory")) db_set_index_memory(atoll(argv[++i]) << 20);
        else if (ARG("--backup-dir", "--backup-dir")) g_bk_dir = argv[++i];
        else if (ARG("--audit", "--audit")) o->cfg.audit_file = argv[++i];
        else if (ARG("--slow-log", "--slow-log")) o->cfg.slow_log = argv[++i];
        else if (ARG("--replica-of", "--replica-of")) o->replica_of = argv[++i];
        else if (ARG("--replica-user", "--replica-user")) o->replica_user = argv[++i];
        else if (ARG("--replica-from", "--replica-from")) o->replica_from = argv[++i];
        else if (ARG("--long-query-time", "--long-query-time")) { double t = atof(argv[++i]) * 1000.0; o->cfg.long_query_ms = t > 0 ? t : 1e-9; } /* 0 = tutte, come MySQL */
        else if (ARG("--mysql-port", "--mysql-port")) { o->cfg.mysql = true; o->cfg.mysql_port = atoi(argv[++i]); }
        else if (ARG("--mysql-socket", "--mysql-socket")) o->cfg.mysql_socket = argv[++i];
        else if (ARG("--backup-every", "--backup-every")) g_bk_every = atoi(argv[++i]);
        else if (ARG("--backup-keep", "--backup-keep")) g_bk_keep = atoi(argv[++i]);
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) o->cfg.quiet = true;
        else if (ARG("--site", "--site")) {
            const char* v = argv[++i];
            const char* eq = strchr(v, '=');
            if (!eq || eq == v || !eq[1] || o->cfg.n_sites >= 64 || strlen(v) >= sizeof(o->site_buf[0])) {
                fprintf(stderr, "--site NAME=FOLDER or --site NAME=http://127.0.0.1:PORT\n");
                return 2;
            }
            snprintf(o->site_buf[o->cfg.n_sites], sizeof(o->site_buf[0]), "%s", v);
            o->site_buf[o->cfg.n_sites][eq - v] = '\0';
            o->sites[o->cfg.n_sites].name = o->site_buf[o->cfg.n_sites];
            o->sites[o->cfg.n_sites].target = o->site_buf[o->cfg.n_sites] + (eq - v) + 1;
            o->cfg.n_sites++;
            o->cfg.sites = o->sites;
        }
        else if (!strcmp(a, "--no-auto-sites")) o->cfg.no_auto_sites = true;
        else if (ARG("--php-version", "--php-version")) {
            const char* v = argv[++i];
            const char* eq = strchr(v, '=');
            if (!eq || eq == v || !eq[1] || o->cfg.n_php_versions >= 16 || strlen(v) >= sizeof(o->php_ver_buf[0])) {
                fprintf(stderr, "--php-version VERSION=PATH_OF_PHP_CGI (e.g. --php-version 8.3=/usr/bin/php-cgi8.3)\n");
                return 2;
            }
            snprintf(o->php_ver_buf[o->cfg.n_php_versions], sizeof(o->php_ver_buf[0]), "%s", v);
            o->php_ver_buf[o->cfg.n_php_versions][eq - v] = '\0';
            o->php_vers[o->cfg.n_php_versions].version = o->php_ver_buf[o->cfg.n_php_versions];
            o->php_vers[o->cfg.n_php_versions].php_cgi = o->php_ver_buf[o->cfg.n_php_versions] + (eq - v) + 1;
            o->cfg.n_php_versions++;
            o->cfg.php_versions = o->php_vers;
        }
        else if (ARG("--site-php", "--site-php")) {
            const char* v = argv[++i];
            const char* eq = strchr(v, '=');
            if (!eq || eq == v || !eq[1] || o->n_site_php >= 64 || strlen(v) >= sizeof(o->site_php_buf[0])) {
                fprintf(stderr, "--site-php NAME=VERSION (e.g. --site-php shop=8.3)\n");
                return 2;
            }
            snprintf(o->site_php_buf[o->n_site_php++], sizeof(o->site_php_buf[0]), "%s", v);
        }
        else if (ARG("--site-proc", "--site-proc")) {
            const char* v = argv[++i];
            const char* eq = strchr(v, '=');
            if (!eq || eq == v || !eq[1] || o->n_site_proc >= 64 || strlen(v) >= sizeof(o->site_proc_buf[0])) {
                fprintf(stderr, "--site-proc NAME=COMMAND (e.g. --site-proc app=\"npm run dev\")\n");
                return 2;
            }
            snprintf(o->site_proc_buf[o->n_site_proc++], sizeof(o->site_proc_buf[0]), "%s", v);
        }
        else if (!strcmp(a, "--allow-procs")) o->cfg.allow_procs = true;
        else if (ARG("--share", "--share")) o->cfg.share = argv[++i];
        else if (ARG("--mail-port", "--mail-port")) { o->cfg.mail = true; o->cfg.mail_port = atoi(argv[++i]); }
        else if (ARG("--redis-port", "--redis-port")) { o->cfg.redis = true; o->cfg.redis_port = atoi(argv[++i]); }
        else if (ARG("--redis-max-mb", "--redis-max-mb")) o->cfg.redis_max_mb = atoi(argv[++i]);
        else if (ARG("--mail-dir", "--mail-dir")) o->cfg.mail_dir = argv[++i];
        else if (ARG("--mail-max-mb", "--mail-max-mb")) o->cfg.mail_max_mb = atoi(argv[++i]);
        else if (ARG("--mail-relay", "--mail-relay")) o->cfg.mail_relay = argv[++i];
        else if (ARG("--mail-relay-ca", "--mail-relay-ca")) o->cfg.mail_relay_ca = argv[++i];
        else if (ARG("--https-port", "--https-port")) { o->cfg.https = true; o->cfg.https_port = atoi(argv[++i]); }
        else if (ARG("--cert-dir", "--cert-dir")) o->cfg.cert_dir = argv[++i];
        else if (!strcmp(a, "--no-http2")) o->cfg.http2 = false;
        else if (!strcmp(a, "--trust-ca")) o->trust_ca = true;
        else if (!strcmp(a, "--renew-ca")) o->renew_ca = true;
        else if (!strcmp(a, "--background")) o->background = true;
        else if (!strcmp(a, "--no-dir-listing")) o->cfg.dir_listing = false;
        else if (!strcmp(a, "--no-htaccess")) o->cfg.no_htaccess = true;
        else if (!strcmp(a, "--cgi")) o->cfg.cgi = true;
        else if (ARG("--import", "--import")) o->import_path = argv[++i];
        else if (!strcmp(a, "--dump") && i + 2 < argc) { o->dump_db = argv[++i]; o->dump_path = argv[++i]; }
        else if (!strcmp(a, "--force")) o->import_force = true;
        else if (ARG("--from-statement", "--from-statement")) o->import_from = atoll(argv[++i]);
        else if (a[0] == '-') { fprintf(stderr, "unknown or incomplete option: %s (see --help)\n", a); return 2; }
        else o->data_dir = a;
        #undef ARG
    }
    return -1;
}

// controlli e valori dedotti dalle opzioni (PHP, siti, backup, token); -1 = si prosegue
static int check_args(MainOpts* o) {
    if (o->cfg.port < 0 || o->cfg.port > 65535) { fprintf(stderr, "invalid port\n"); return 2; }
    if (o->cfg.default_db && strpbrk(o->cfg.default_db, "/\\")) {   // -d è il database, non la cartella dei dati
        fprintf(stderr, "-d %s: -d is a database name; did you mean the data directory? pass it as the last argument\n",
                o->cfg.default_db);
        return 2;
    }
    if (o->php_arg && o->cfg.php_fcgi) { fprintf(stderr, "use either --php or --php-fcgi\n"); return 2; }
    if ((o->php_arg || o->cfg.php_fcgi) && !o->cfg.static_dir && !o->cfg.n_sites) { fprintf(stderr, "PHP runs the files of the web folder: add --static DIR\n"); return 2; }
    if (o->php_arg) {
        if (!strcmp(o->php_arg, "auto")) {
            if (!fcgi_find_php_cgi(o->php_path, sizeof(o->php_path))) {
                fprintf(stderr, "php-cgi not found: put PHP in a php/ folder next to segvault-server, add it to the PATH,\n"
                                "or give its path with --php /path/to/php-cgi\n");
                return 2;
            }
            o->cfg.php_cgi = o->php_path;
        } else o->cfg.php_cgi = o->php_arg;
        // P4.7: le altre versioni installate (dopo quelle date a mano, che vincono sulla stessa versione)
        int nf = fcgi_find_php_versions(o->php_found, 16);
        for (int k = 0; k < nf && o->cfg.n_php_versions < 16; k++) {
            o->php_vers[o->cfg.n_php_versions].version = o->php_found[k].version;
            o->php_vers[o->cfg.n_php_versions].php_cgi = o->php_found[k].path;
            o->cfg.n_php_versions++;
            o->cfg.php_versions = o->php_vers;
        }
    }
    for (int k = 0; k < o->n_site_php; k++) {                // --site-php NAME=V: un sito dato con --site
        char* eq = strchr(o->site_php_buf[k], '=');
        *eq = '\0';
        int found = -1;
        for (int j = 0; j < o->cfg.n_sites; j++) if (!strcasecmp(o->sites[j].name, o->site_php_buf[k])) found = j;
        if (found < 0) {
            fprintf(stderr, "--site-php %s: no --site with that name (for a folder of --static, write the version in\n"
                            "its .php-version file)\n", o->site_php_buf[k]);
            return 2;
        }
        o->sites[found].php = eq + 1;
    }
    for (int k = 0; k < o->n_site_proc; k++) {               // --site-proc NAME=COMMAND: un sito dato con --site
        char* eq = strchr(o->site_proc_buf[k], '=');
        *eq = '\0';
        int found = -1;
        for (int j = 0; j < o->cfg.n_sites; j++) if (!strcasecmp(o->sites[j].name, o->site_proc_buf[k])) found = j;
        if (found < 0) { fprintf(stderr, "--site-proc %s: no --site with that name\n", o->site_proc_buf[k]); return 2; }
        o->sites[found].proc = eq + 1;
    }
    if (o->cfg.timeout_ms < 0) o->cfg.timeout_ms = 0;
    if (g_bk_dir && g_bk_every <= 0) g_bk_every = 60;
    if (g_bk_keep < 1) g_bk_keep = 1;
    if (g_bk_every > 0 && !g_bk_dir) { fprintf(stderr, "--backup-every needs --backup-dir\n"); return 2; }
    if (o->cfg.token && !strcmp(o->cfg.token, "auto")) {
        if (!sv_random_token(o->auto_token, 24)) { fprintf(stderr, "cannot generate a random token\n"); return 1; }
        o->cfg.token = o->auto_token;
        printf("token: %s\n", o->auto_token);
    }

    // una porta aperta sulla rete senza token = chiunque esegue SQL arbitrario
    bool local = !strncmp(o->cfg.bind_addr, "127.", 4);
    if (!local && !(o->cfg.token && o->cfg.token[0]) && !o->cfg.require_login && !o->no_auth && !o->root_env) {
        fprintf(stderr, "refusing to listen on %s without a token: anyone on the network could run any SQL.\n"
                        "Use --token TOKEN (or SEGVAULT_TOKEN), SEGVAULT_ROOT_PASSWORD, --users (logins), or --no-auth if you really mean it.\n", o->cfg.bind_addr);
        return 2;
    }

    return -1;
}

// cartella dei dati, certificati (--renew-ca / --trust-ca escono qui), registro, socket, chiavi; -1 = si prosegue
static int prepare_dirs(MainOpts* o) {
    {                                       // anche le cartelle intermedie (come mkdir -p)
        char part[1024];
        snprintf(part, sizeof(part), "%s", o->data_dir);
        for (char* q = part + 1; ; q++) {
            if (*q == '/' || *q == '\\' || !*q) {
                char c = *q;
                *q = '\0';
#ifdef _WIN32
                _mkdir(part);
#else
                mkdir(part, c ? 0755 : 0700);   // la cartella dei dati: solo il proprietario
#endif
                *q = c;
                if (!c) break;
            }
        }
    }
    static char cert_dir_buf[1200];
    if (!o->cfg.cert_dir) {
        snprintf(cert_dir_buf, sizeof(cert_dir_buf), "%s/certs", o->data_dir);
        o->cfg.cert_dir = cert_dir_buf;
    }
    if (o->renew_ca) {                     // CA nuova con i name constraints (P3.10) ed esce
        char out[2000];
        int r = tls_renew_ca(o->cfg.cert_dir, out, sizeof(out));
        fputs(out, r ? stderr : stdout);
        return r;
    }
    if (o->trust_ca) {                     // installa la CA locale tra quelle fidate ed esce
        char out[4000];
        int r = tls_trust_ca(o->cfg.cert_dir, out, sizeof(out));
        fputs(out, r ? stderr : stdout);
        return r;
    }
    if (o->background) {                   // avviato all'accesso (servizio su Windows): niente console, registro in un file
        static char logp[1200];
        snprintf(logp, sizeof(logp), "%s/segvault-server.log", o->data_dir);
        sv_service_background(logp);
    }
#ifndef _WIN32
    static char mysql_sock_buf[1200];                    // MySQL anche su <dati>/mysql.sock: mysqli('localhost') di PHP
    if (o->cfg.mysql && !o->cfg.mysql_socket) {
        snprintf(mysql_sock_buf, sizeof(mysql_sock_buf), "%s/mysql.sock", o->data_dir);
        if (strlen(mysql_sock_buf) < 100) o->cfg.mysql_socket = mysql_sock_buf;
    }
#endif
    static char admin_key_buf[1200];            // chiave delle pagine di amministrazione (solo il proprietario)
    snprintf(admin_key_buf, sizeof(admin_key_buf), "%s/admin-key", o->data_dir);
    o->cfg.admin_key_file = admin_key_buf;
    static char mail_dir_buf[1200];
    if (o->cfg.mail && !o->cfg.mail_dir) {
        snprintf(mail_dir_buf, sizeof(mail_dir_buf), "%s/mail", o->data_dir);
        o->cfg.mail_dir = mail_dir_buf;
    }
    return -1;
}

// apre il motore: password di root, --synchronous, --import / --dump (escono qui), primo utente; -1 = si prosegue
static int open_engine(MainOpts* o) {
    bool fresh_data;                        // cartella dei dati nuova: riceve la password di root (P4.21)
    {
        char dbf[1200];
        snprintf(dbf, sizeof(dbf), "%s/segvault.db", o->data_dir);
        FILE* t = fopen(dbf, "rb");
        fresh_data = t == NULL;
        if (t) fclose(t);
    }
    if (!db_init(o->data_dir)) {
        fprintf(stderr, "cannot open the data directory '%s': %s\n", o->data_dir, db_init_error());
        return 1;
    }
    // P4.21: password di root. Cartella nuova: generata e salvata (DATA_DIR/root-password, solo il proprietario);
    // cartella che ne ha già una: quella; cartella di prima senza file, o --open: modalità aperta come prima
    if (!o->open_root && !(o->cfg.token && o->cfg.token[0]) && !o->cfg.require_login &&
        (o->root_env || sv_root_password(o->data_dir, fresh_data, o->root_pw, sizeof(o->root_pw), &o->root_created)))
        o->cfg.root_password = o->root_pw;
    else if (fresh_data && !o->root_env && !o->open_root && !(o->cfg.token && o->cfg.token[0]) && !o->cfg.require_login)
        fprintf(stderr, "warning: cannot create %s/root-password: the server runs in open mode\n", o->data_dir);
    if (o->sync_mode && !db_set_synchronous(o->sync_mode)) {
        fprintf(stderr, "--synchronous must be OFF, NORMAL or FULL\n");
        db_shutdown();
        return 1;
    }
    if (o->import_path) return run_import(o->import_path, o->cfg.default_db, o->import_force, o->import_from);
    if (o->dump_db) {
        SqlDumpStats st;
        char err[400];
        bool ok = sql_dump_database(o->dump_db, o->dump_path, &st, err, sizeof(err));
        if (ok) fprintf(stderr, "dump of %s: %d tables, %lld rows written to %s\n", o->dump_db, st.tables, st.rows, o->dump_path);
        else fprintf(stderr, "dump not written: %s\n", err);
        db_shutdown();
        return ok ? 0 : 1;
    }

    // --users senza utenti né token: nessuno potrebbe entrare per creare il primo utente
    if (o->cfg.require_login && !(o->cfg.token && o->cfg.token[0]) && !db_has_users()) {
        if (!sv_random_token(o->auto_token, 24)) { fprintf(stderr, "cannot generate a random token\n"); db_shutdown(); return 1; }
        o->cfg.token = o->auto_token;
        printf("no users yet: create the first one with this token (Authorization: Bearer %s),\n"
               "  e.g. CREATE USER admin IDENTIFIED BY '...'; GRANT ALL ON *.* TO admin WITH GRANT OPTION\n", o->auto_token);
    }

    return -1;
}

// indirizzi e servizi attivi
static void print_banner(MainOpts* o) {
    // 0.0.0.0 non si apre nel browser: si mostra l'indirizzo locale
    const char* host = strcmp(o->cfg.bind_addr, "0.0.0.0") ? o->cfg.bind_addr : "127.0.0.1";
    int port = sv_server_port(g_server);
    printf("SegVault %s server (data: %s%s)\n", SV_VERSION_STR, o->data_dir,
           o->cfg.require_login ? ", login required" : o->cfg.token && o->cfg.token[0] ? ", token required" : "");
    if (o->cfg.static_dir) printf("  web site: http://%s:%d/          (files of %s)\n", host, port, o->cfg.static_dir);
    if (o->cfg.static_dir && !o->cfg.no_auto_sites)
        printf("  sites:    http://FOLDER.localhost:%d/  (every folder of the web site; list on the admin page below)\n", port);
    for (int i = 0; i < o->cfg.n_sites; i++)
        printf("  site:     http://%s%s:%d/  -> %s\n", o->cfg.sites[i].name, strchr(o->cfg.sites[i].name, '.') ? "" : ".localhost", port, o->cfg.sites[i].target);
    if (sv_server_php(g_server)[0]) {
        printf("  PHP:      %s\n", sv_server_php(g_server));
        if (!o->cfg.mysql) printf("            (scripts reach the database with mysqli / PDO if you add --mysql-port 3306)\n");
    }
    if (sv_server_https_port(g_server))
        printf("  https:    https://localhost:%d/  (%s; trust it once with --trust-ca)\n", sv_server_https_port(g_server), sv_server_tls_info(g_server));
    if (sv_server_redis_port(g_server))
        printf("  redis:    redis://127.0.0.1:%d   (Laravel REDIS_PORT, WordPress WP_REDIS_PORT; no Lua scripts)\n", sv_server_redis_port(g_server));
    if (sv_server_mail_port(g_server))
        printf("  mail:     smtp://127.0.0.1:%d  -> http://" SV_ADMIN_HOST ":%d/.segvault/mail/  (%d messages)\n",
               sv_server_mail_port(g_server), port, sv_server_mail_count(g_server));
    {   // pagine di amministrazione (cruscotto, posta): un'origine tutta loro e un link monouso per entrare
        char al[400];
        if (sv_server_admin_link(g_server, NULL, al, sizeof(al)))
            printf("  admin:    %s\n            (opens the dashboard once, valid 10 minutes; a new one: POST %s/admin-link)\n", al,
                   sv_server_api_prefix(g_server)[0] ? sv_server_api_prefix(g_server) : "/api/v1");
    }
    if (sv_server_api_prefix(g_server)[0]) printf("  API:      http://%s:%d%s\n", host, port, sv_server_api_prefix(g_server));
    else printf("  API:      off (--api-prefix none)\n");
    if (o->cfg.mysql) printf("  MySQL:    %s:%d   (e.g. mysql -h %s -P %d -u root%s)\n", host, sv_server_mysql_port(g_server), host,
                          sv_server_mysql_port(g_server), o->cfg.root_password ? " -p" : "");
    if (o->cfg.root_password && o->root_created)
        printf("  root:     password %s  (new data directory; saved in %s/root-password, readable only by you)\n", o->root_pw, o->data_dir);
    else if (o->root_env) printf("  root:     password from SEGVAULT_ROOT_PASSWORD\n");
    else if (o->cfg.root_password)
        printf("  root:     password in %s/root-password\n", o->data_dir);
    if (o->cfg.root_password)
        printf("            (your own OS user logs in without it over the Unix socket%s; --open turns it off)\n",
#ifdef __linux__
               " and local TCP"
#else
               ""
#endif
        );
}

int main(int argc, char** argv) {
    // "segvault-server --sendmail PORTA [-f mittente] [-t] [-i]": il sendmail_path di PHP (vedi mail.h)
    if (argc >= 3 && !strcmp(argv[1], "--sendmail")) return mail_sendmail_main(atoi(argv[2]), argc - 3, argv + 3);
    if (argc == 3 && !strcmp(argv[1], "--verify-backup")) {   // PD2: 0 = integro, 1 = problemi, 2 = non si apre
        char err[600];
        int n = db_verify_backup(argv[2], stdout, err, sizeof(err));
        if (n < 0) { fprintf(stderr, "backup not verified: %s\n", err); return 2; }
        if (n) printf("backup %s: %d problem%s found\n", argv[2], n, n == 1 ? "" : "s");
        else printf("backup %s: OK\n", argv[2]);
        return n ? 1 : 0;
    }
    static MainOpts mo;   // in .bss: un inizializzatore la metterebbe tutta (195 KB) dentro l'eseguibile
    MainOpts* o = &mo;
    o->cfg.bind_addr = "127.0.0.1"; o->cfg.port = 8484; o->cfg.timeout_ms = 30000;
    o->cfg.dir_listing = true; o->cfg.http2 = true; o->data_dir = "./data";
    int rc;
    if ((rc = parse_args(o, argc, argv)) >= 0) return rc;
    if ((rc = check_args(o)) >= 0) return rc;
    if ((rc = prepare_dirs(o)) >= 0) return rc;
    if ((rc = open_engine(o)) >= 0) return rc;

    char err[1300];
    g_server = sv_server_start(&o->cfg, err, sizeof(err));
    if (!g_server) {
        fprintf(stderr, "%s\n", err);
        db_shutdown();
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    print_banner(o);
    if (g_bk_dir) {
#ifdef _WIN32
        _mkdir(g_bk_dir);
        HANDLE bt = CreateThread(NULL, 0, backup_thread, NULL, 0, NULL);
        if (bt) CloseHandle(bt);
#else
        mkdir(g_bk_dir, 0755);
        pthread_t bt;
        if (pthread_create(&bt, NULL, backup_thread, NULL) == 0) pthread_detach(bt);
#endif
        printf("  backups:  every %d min in %s (last %d kept)\n", g_bk_every, g_bk_dir, g_bk_keep);
    }
    Replica* rep = NULL;
    if (o->replica_of && !(rep = start_replica(o, err, sizeof(err)))) {
        fprintf(stderr, "%s\n", err);
        sv_server_free(g_server);
        db_shutdown();
        return 2;
    }
    fflush(stdout);

    sv_server_run(g_server);

    printf("shutting down...\n");
    g_bk_stop = 1;
    replica_stop(rep);                  // prima del server: usa il suo exec_mx
    sv_server_free(g_server);
    db_shutdown();                      // WAL e catalogo scritti su disco
    return 0;
}
