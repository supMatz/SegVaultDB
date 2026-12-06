/*
SCOPO: client FastCGI e gruppo di processi php-cgi (vedi fastcgi.h).
*/
#include "common.h"
#include "fastcgi.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <dirent.h>
#include <ctype.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  typedef SOCKET sock_t;
  #define BAD_SOCK INVALID_SOCKET
  #define sock_close closesocket
  #define SEND_FLAGS 0
  typedef CRITICAL_SECTION fc_mutex;
  static void mx_init(fc_mutex* m)    { InitializeCriticalSection(m); }
  static void mx_lock(fc_mutex* m)    { EnterCriticalSection(m); }
  static void mx_unlock(fc_mutex* m)  { LeaveCriticalSection(m); }
  static void mx_destroy(fc_mutex* m) { DeleteCriticalSection(m); }
  static void sleep_ms(int ms) { Sleep((DWORD)ms); }
  static double now_ms(void) { return (double)GetTickCount64(); }
  #define PATH_SEP ';'
  #define PHP_CGI_NAME "php-cgi.exe"
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <pthread.h>
  #include <signal.h>
  #ifdef __linux__
  #include <sys/prctl.h>
  #endif
  #include <sys/socket.h>
  #include <sys/syscall.h>
  #include <sys/un.h>
  #include <sys/wait.h>
  #include <unistd.h>
  typedef int sock_t;
  #define BAD_SOCK (-1)
  #define sock_close close
  #define SEND_FLAGS MSG_NOSIGNAL
  typedef pthread_mutex_t fc_mutex;
  static void mx_init(fc_mutex* m)    { pthread_mutex_init(m, NULL); }
  static void mx_lock(fc_mutex* m)    { pthread_mutex_lock(m); }
  static void mx_unlock(fc_mutex* m)  { pthread_mutex_unlock(m); }
  static void mx_destroy(fc_mutex* m) { pthread_mutex_destroy(m); }
  static void sleep_ms(int ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
  static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }
  #define PATH_SEP ':'
  #define PHP_CGI_NAME "php-cgi"
  extern char** environ;
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0                  // Windows / macOS: nessun flag (Windows non eredita i socket: P2.10)
#endif

// tipi dei record FastCGI
enum { FCGI_BEGIN_REQUEST = 1, FCGI_ABORT_REQUEST = 2, FCGI_END_REQUEST = 3, FCGI_PARAMS = 4,
       FCGI_STDIN = 5, FCGI_STDOUT = 6, FCGI_STDERR = 7 };
#define FCGI_RESPONDER 1
#define FCGI_MAX_CONTENT 65535
#define START_WAIT_MS   5000     // tempo per un php-cgi appena avviato prima di accettare connessioni
#define BUSY_WAIT_MS    30000    // attesa massima di un processo libero

typedef struct {
    int    port;
    bool   busy;                 // una richiesta lo sta usando
    bool   started;              // il processo è stato avviato almeno una volta
#ifdef _WIN32
    HANDLE proc;
#else
    pid_t  pid;
    char   sock[108];            // socket Unix del processo, in una cartella 0700 (niente porta TCP aperta a tutti)
#endif
} FcgiWorker;

struct FcgiPool {
    // backend esterno
    bool        external;
    bool        unix_sock;
    char        host[256];
    int         port;
    // processi avviati da qui
    char*       exe;
    char**      args;            // argv dei processi: exe, -d k=v ..., -b, (porta), NULL
    int         n_args;
    char*       cmd_ini;         // Windows: le stesse impostazioni nella riga di comando
    int         n;
    FcgiWorker* w;
    int         next;            // giro dei processi (round robin)
    fc_mutex    mx;
    char        desc[600];
#ifdef _WIN32
    HANDLE      job;             // i processi figli muoiono con SegVault
#else
    char**      envp;            // ambiente dei figli (preparato prima di fork)
    int         max_fd;
    char        sockdir[64];     // cartella privata (mkdtemp, 0700) con i socket dei processi
    // PR_SET_PDEATHSIG vale per il *thread* che fa fork: un php-cgi avviato dal thread di una connessione
    // morirebbe con quella. Tutti i processi nascono quindi da un thread che vive quanto il gruppo.
    pthread_t       spawner;
    bool            spawner_on, spawner_stop;
    pthread_mutex_t sp_mx, sp_req_mx;   // sp_req_mx: una richiesta di avvio alla volta
    pthread_cond_t  sp_cv;
    FcgiWorker*     sp_w;               // processo da avviare (NULL = niente da fare)
    bool            sp_done, sp_ok;
    char            sp_err[256];
#endif
};

// ── socket ──────────────────────────────────────────────────────

static void set_timeouts(sock_t fd, int ms) {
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

static bool send_all(sock_t fd, const void* data, size_t n) {
    const char* p = data;
    while (n > 0) {
        int w = (int)send(fd, p, n > (1u << 30) ? (1 << 30) : (int)n, SEND_FLAGS);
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

// 1 = letti n byte, 0 = connessione chiusa, -1 = errore / tempo scaduto
static int recv_all(sock_t fd, void* data, size_t n) {
    char* p = data;
    while (n > 0) {
        int r = (int)recv(fd, p, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (r == 0) return 0;
        if (r < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static sock_t connect_tcp(const char* host, int port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return BAD_SOCK;
    sock_t fd = socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, res->ai_protocol);
    if (fd != BAD_SOCK && connect(fd, res->ai_addr, (int)res->ai_addrlen) != 0) { sock_close(fd); fd = BAD_SOCK; }
    freeaddrinfo(res);
    if (fd != BAD_SOCK) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
    }
    return fd;
}

#ifndef _WIN32
static sock_t connect_unix(const char* path) {
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(a.sun_path)) return BAD_SOCK;
    strcpy(a.sun_path, path);
    sock_t fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd != BAD_SOCK && connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); fd = BAD_SOCK; }
    return fd;
}
#endif

// una porta TCP libera su 127.0.0.1 (il sistema ne sceglie una, poi la si lascia a php-cgi)
static int free_port(void) {
    sock_t fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == BAD_SOCK) return 0;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    int port = 0;
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0 && getsockname(fd, (struct sockaddr*)&a, &al) == 0) port = ntohs(a.sin_port);
    sock_close(fd);
    return port;
}

// ── processi php-cgi ────────────────────────────────────────────

static bool worker_alive(FcgiWorker* w) {
#ifdef _WIN32
    return w->proc && WaitForSingleObject(w->proc, 0) == WAIT_TIMEOUT;
#else
    if (w->pid <= 0) return false;
    int st;
    pid_t r = waitpid(w->pid, &st, WNOHANG);
    if (r == 0) return true;
    w->pid = 0;                                 // uscito (o non più nostro figlio)
    return false;
#endif
}

static void worker_kill(FcgiWorker* w) {
#ifdef _WIN32
    if (w->proc) {
        TerminateProcess(w->proc, 0);
        WaitForSingleObject(w->proc, 2000);
        CloseHandle(w->proc);
        w->proc = NULL;
    }
#else
    if (w->pid > 0) {
        kill(w->pid, SIGTERM);
        int st;
        for (int i = 0; i < 100 && waitpid(w->pid, &st, WNOHANG) == 0; i++) sleep_ms(10);
        if (waitpid(w->pid, &st, WNOHANG) == 0) { kill(w->pid, SIGKILL); waitpid(w->pid, &st, 0); }
        w->pid = 0;
    }
#endif
}

// connessione a un processo del gruppo: socket Unix privato (POSIX) o porta di 127.0.0.1 (Windows)
static sock_t worker_connect(FcgiWorker* w) {
#ifndef _WIN32
    if (w->sock[0]) return connect_unix(w->sock);
#endif
    return connect_tcp("127.0.0.1", w->port);
}

static bool worker_start(FcgiPool* p, FcgiWorker* w, char* err, size_t errsz) {
    worker_kill(w);
    char bind_arg[128];
#ifndef _WIN32
    // php-cgi -b PERCORSO ascolta su un socket Unix: dentro una cartella 0700 lo raggiunge solo questo
    // utente (sulla porta TCP di 127.0.0.1 qualsiasi utente locale poteva eseguire PHP come SegVault)
    if (p->sockdir[0]) {
        snprintf(w->sock, sizeof(w->sock), "%s/w%d.sock", p->sockdir, (int)(w - p->w));
        unlink(w->sock);
        snprintf(bind_arg, sizeof(bind_arg), "%s", w->sock);
    } else
#endif
    {
        w->port = free_port();
        if (!w->port) { snprintf(err, errsz, "no free port for php-cgi"); return false; }
        snprintf(bind_arg, sizeof(bind_arg), "127.0.0.1:%d", w->port);
    }
#ifdef _WIN32
    // riga di comando della lunghezza che serve (P3.11: 4 400 byte, troncata senza avviso con molte impostazioni -d);
    // oltre il limite di Windows (32 767) CreateProcess fallisce con un errore
    size_t cl = strlen(p->exe) + (p->cmd_ini ? strlen(p->cmd_ini) : 0) + strlen(bind_arg) + 16;
    char* cmd = malloc(cl);
    if (!cmd) { snprintf(err, errsz, "out of memory"); return false; }
    snprintf(cmd, cl, "\"%s\"%s -b %s", p->exe, p->cmd_ini ? p->cmd_ini : "", bind_arg);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        snprintf(err, errsz, "cannot start %s (error %lu)", p->exe, (unsigned long)GetLastError());
        free(cmd);
        return false;
    }
    free(cmd);
    if (p->job) AssignProcessToJobObject(p->job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    w->proc = pi.hProcess;
#else
    // tutti gli argomenti (P3.11: oltre 76 si perdevano senza avviso); allocato prima di fork
    char** argv = malloc(sizeof(char*) * (size_t)(p->n_args + 3));
    if (!argv) { snprintf(err, errsz, "out of memory"); return false; }
    int na = 0;
    for (int i = 0; i < p->n_args; i++) argv[na++] = p->args[i];
    argv[na++] = "-b";
    argv[na++] = bind_arg;
    argv[na] = NULL;
    int max_fd = p->max_fd;
    pid_t pid = fork();
    if (pid < 0) { snprintf(err, errsz, "fork failed: %s", strerror(errno)); free(argv); return false; }
    if (pid == 0) {
        // figlio: solo chiamate sicure dopo fork in un processo con più thread
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGTERM);          // se SegVault muore, muore anche php-cgi (solo Linux)
#endif
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); }
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
            for (int fd = 3; fd < max_fd; fd++) close(fd);   // socket del server: non vanno ereditati
        execve(argv[0], argv, p->envp);
        _exit(127);
    }
    free(argv);
    w->pid = pid;
#endif
    w->started = true;
    return true;
}

#ifndef _WIN32
static void* spawner_main(void* arg) {
    FcgiPool* p = arg;
    pthread_mutex_lock(&p->sp_mx);
    while (!p->spawner_stop) {
        if (p->sp_w && !p->sp_done) {
            FcgiWorker* w = p->sp_w;
            pthread_mutex_unlock(&p->sp_mx);
            char err[256] = "";
            bool ok = worker_start(p, w, err, sizeof(err));
            pthread_mutex_lock(&p->sp_mx);
            p->sp_ok = ok;
            snprintf(p->sp_err, sizeof(p->sp_err), "%s", err);
            p->sp_done = true;
            pthread_cond_broadcast(&p->sp_cv);
        } else pthread_cond_wait(&p->sp_cv, &p->sp_mx);
    }
    pthread_mutex_unlock(&p->sp_mx);
    return NULL;
}
#endif

// avvia (o riavvia) un processo; su Linux lo fa il thread spawner
static bool worker_launch(FcgiPool* p, FcgiWorker* w, char* err, size_t errsz) {
#ifdef _WIN32
    return worker_start(p, w, err, errsz);
#else
    pthread_mutex_lock(&p->sp_req_mx);
    pthread_mutex_lock(&p->sp_mx);
    p->sp_w = w;
    p->sp_done = false;
    pthread_cond_broadcast(&p->sp_cv);
    while (!p->sp_done) pthread_cond_wait(&p->sp_cv, &p->sp_mx);
    bool ok = p->sp_ok;
    snprintf(err, errsz, "%s", p->sp_err);
    p->sp_w = NULL;
    pthread_mutex_unlock(&p->sp_mx);
    pthread_mutex_unlock(&p->sp_req_mx);
    return ok;
#endif
}

// ── record FastCGI ──────────────────────────────────────────────

static void rec_head(uint8_t h[8], int type, size_t len) {
    h[0] = 1;                      // versione
    h[1] = (uint8_t)type;
    h[2] = 0; h[3] = 1;            // id della richiesta: 1 (una richiesta per connessione)
    h[4] = (uint8_t)(len >> 8); h[5] = (uint8_t)len;
    h[6] = 0; h[7] = 0;            // niente padding
}

static bool send_stream(sock_t fd, int type, const char* data, size_t n) {
    uint8_t h[8];
    while (n > 0) {
        size_t k = n > FCGI_MAX_CONTENT ? FCGI_MAX_CONTENT : n;
        rec_head(h, type, k);
        if (!send_all(fd, h, 8) || !send_all(fd, data, k)) return false;
        data += k;
        n -= k;
    }
    rec_head(h, type, 0);          // record vuoto: fine dello stream
    return send_all(fd, h, 8);
}

static void put_len(JsonBuf* b, size_t n) {
    if (n < 128) { char c = (char)n; jb_raw(b, &c, 1); return; }
    char c[4] = { (char)(0x80 | ((n >> 24) & 0x7f)), (char)(n >> 16), (char)(n >> 8), (char)n };
    jb_raw(b, c, 4);
}

// conversazione su una connessione aperta
static int fcgi_talk(sock_t fd, const FcgiParam* params, int nparams, const char* body, size_t body_len,
                     size_t max_out, JsonBuf* out, JsonBuf* errout, char* err, size_t errsz,
                     FcgiOnOutput on_output, void* ctx) {
    size_t total = 0;
    uint8_t begin[16];
    rec_head(begin, FCGI_BEGIN_REQUEST, 8);
    memset(begin + 8, 0, 8);
    begin[9] = FCGI_RESPONDER;     // ruolo; flag 0 = il backend chiude la connessione alla fine
    JsonBuf pb = {0};
    for (int i = 0; i < nparams; i++) {
        const char* v = params[i].value ? params[i].value : "";
        size_t nl = strlen(params[i].name), vl = strlen(v);
        put_len(&pb, nl);
        put_len(&pb, vl);
        jb_raw(&pb, params[i].name, nl);
        jb_raw(&pb, v, vl);
    }
    if (pb.oom) { free(pb.data); snprintf(err, errsz, "out of memory"); return 500; }
    bool ok = send_all(fd, begin, 16) && send_stream(fd, FCGI_PARAMS, pb.data, pb.len) &&
              send_stream(fd, FCGI_STDIN, body, body_len);
    free(pb.data);
    if (!ok) { snprintf(err, errsz, "PHP closed the connection"); return 502; }

    char content[FCGI_MAX_CONTENT + 256];
    for (;;) {
        uint8_t h[8];
        int r = recv_all(fd, h, 8);
        if (r == 0) { snprintf(err, errsz, "PHP closed the connection before the end of the response"); return 502; }
        if (r < 0) { snprintf(err, errsz, "PHP did not answer in time"); return 504; }
        size_t len = (size_t)h[4] << 8 | h[5];
        size_t pad = h[6];
        if (h[0] != 1) { snprintf(err, errsz, "PHP sent a malformed FastCGI record"); return 502; }
        r = recv_all(fd, content, len + pad);
        if (r <= 0) { snprintf(err, errsz, r < 0 ? "PHP did not answer in time" : "PHP closed the connection"); return r < 0 ? 504 : 502; }
        if (h[1] == FCGI_STDOUT) {
            total += len;
            if ((on_output ? out->len + len : total) > max_out) { snprintf(err, errsz, "PHP response larger than %llu MB", (unsigned long long)(max_out >> 20)); return 502; }
            jb_raw(out, content, len);
            if (on_output && len && !out->oom && !on_output(ctx, out)) { snprintf(err, errsz, "the client went away"); return 499; }
        } else if (h[1] == FCGI_STDERR) {
            if (errout->len < (1u << 20)) jb_raw(errout, content, len);
        } else if (h[1] == FCGI_END_REQUEST) {
            if (len >= 5 && content[4] != 0) {      // protocolStatus: 1 = troppe connessioni, 2 = ruolo, 3 = sovraccarico
                snprintf(err, errsz, "PHP refused the request (FastCGI status %d)", content[4]);
                return 503;
            }
            if (out->oom) { snprintf(err, errsz, "out of memory"); return 500; }
            return 0;
        }
        // altri tipi (FCGI_GET_VALUES_RESULT, FCGI_UNKNOWN_TYPE): ignorati
    }
}

// ── API ─────────────────────────────────────────────────────────

FcgiPool* fcgi_pool_spawn(const char* php_cgi, int workers, const char* const* ini, int n_ini, char* err, size_t errsz) {
    if (workers <= 0) workers = 4;
    if (workers > 64) workers = 64;
    FcgiPool* p = calloc(1, sizeof(FcgiPool));
    if (!p) { snprintf(err, errsz, "out of memory"); return NULL; }
    p->exe = strdup(php_cgi);
    p->args = calloc((size_t)(1 + 2 * n_ini + 1), sizeof(char*));
    if (p->args) {
        p->args[p->n_args++] = p->exe;
        JsonBuf cmd = {0};
        for (int i = 0; i < n_ini; i++) {
            p->args[p->n_args++] = strdup("-d");
            p->args[p->n_args++] = strdup(ini[i]);
            jb_lit(&cmd, " -d \"");
            jb_raw(&cmd, ini[i], strlen(ini[i]));
            jb_lit(&cmd, "\"");
        }
        p->cmd_ini = cmd.data;
    }
    p->n = workers;
    p->w = calloc((size_t)workers, sizeof(FcgiWorker));
#ifndef _WIN32
    {
        const char* td = getenv("TMPDIR");
        if (!td || !td[0] || strlen(td) > 30) td = "/tmp";
        snprintf(p->sockdir, sizeof(p->sockdir), "%s/segvault-php-XXXXXX", td);
        if (!mkdtemp(p->sockdir)) p->sockdir[0] = '\0';   // senza cartella privata: porta TCP come prima
    }
#endif
    mx_init(&p->mx);
    snprintf(p->desc, sizeof(p->desc), "php-cgi x%d (%.500s)", workers, php_cgi);
    if (!p->exe || !p->w) { snprintf(err, errsz, "out of memory"); fcgi_pool_free(p); return NULL; }
    struct stat st;
    if (stat(php_cgi, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
        snprintf(err, errsz, "php-cgi not found: %.300s", php_cgi);
        fcgi_pool_free(p);
        return NULL;
    }
#ifdef _WIN32
    // PHP_FCGI_MAX_REQUESTS=0: un processo serve richieste senza limite (se esce viene riavviato)
    SetEnvironmentVariableA("PHP_FCGI_MAX_REQUESTS", "0");
    SetEnvironmentVariableA("PHP_FCGI_CHILDREN", "0");
    p->job = CreateJobObjectA(NULL, NULL);
    if (p->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
#else
    // ambiente dei figli: quello di SegVault con PHP_FCGI_* impostati (un processo = una richiesta alla volta)
    int ne = 0;
    while (environ && environ[ne]) ne++;
    p->envp = calloc((size_t)ne + 3, sizeof(char*));
    if (!p->envp) { snprintf(err, errsz, "out of memory"); fcgi_pool_free(p); return NULL; }
    int k = 0;
    for (int i = 0; i < ne; i++)
        if (strncmp(environ[i], "PHP_FCGI_CHILDREN=", 18) && strncmp(environ[i], "PHP_FCGI_MAX_REQUESTS=", 22))
            p->envp[k++] = environ[i];
    p->envp[k++] = "PHP_FCGI_CHILDREN=0";
    p->envp[k++] = "PHP_FCGI_MAX_REQUESTS=0";
    long mf = sysconf(_SC_OPEN_MAX);
    p->max_fd = mf > 0 && mf < 65536 ? (int)mf : 65536;
    pthread_mutex_init(&p->sp_mx, NULL);
    pthread_mutex_init(&p->sp_req_mx, NULL);
    pthread_cond_init(&p->sp_cv, NULL);
    if (pthread_create(&p->spawner, NULL, spawner_main, p) != 0) {
        snprintf(err, errsz, "cannot start the PHP supervisor thread");
        pthread_mutex_destroy(&p->sp_mx);
        pthread_mutex_destroy(&p->sp_req_mx);
        pthread_cond_destroy(&p->sp_cv);
        fcgi_pool_free(p);
        return NULL;
    }
    p->spawner_on = true;
#endif
    for (int i = 0; i < workers; i++)
        if (!worker_launch(p, &p->w[i], err, errsz)) { fcgi_pool_free(p); return NULL; }
    // il primo processo deve accettare connessioni: altrimenti php-cgi non è un php-cgi (o manca una libreria)
    double t0 = now_ms();
    for (;;) {
        sock_t fd = worker_connect(&p->w[0]);
        if (fd != BAD_SOCK) { sock_close(fd); break; }
        if (!worker_alive(&p->w[0])) {
            snprintf(err, errsz, "%.300s exited right after starting (is it php-cgi, not php?)", php_cgi);
            fcgi_pool_free(p);
            return NULL;
        }
        if (now_ms() - t0 > START_WAIT_MS) {
            snprintf(err, errsz, "%.300s does not accept FastCGI connections", php_cgi);
            fcgi_pool_free(p);
            return NULL;
        }
        sleep_ms(20);
    }
    return p;
}

FcgiPool* fcgi_pool_external(const char* addr, char* err, size_t errsz) {
    FcgiPool* p = calloc(1, sizeof(FcgiPool));
    if (!p) { snprintf(err, errsz, "out of memory"); return NULL; }
    p->external = true;
    mx_init(&p->mx);
    snprintf(p->desc, sizeof(p->desc), "FastCGI %.500s", addr);
    if (!strncmp(addr, "unix:", 5) || addr[0] == '/') {
#ifdef _WIN32
        snprintf(err, errsz, "unix sockets are not available on Windows: use host:port");
        fcgi_pool_free(p);
        return NULL;
#else
        p->unix_sock = true;
        snprintf(p->host, sizeof(p->host), "%s", addr[0] == '/' ? addr : addr + 5);
        return p;
#endif
    }
    const char* colon = strrchr(addr, ':');
    if (!colon || colon == addr || (size_t)(colon - addr) >= sizeof(p->host) || atoi(colon + 1) <= 0 || atoi(colon + 1) > 65535) {
        snprintf(err, errsz, "FastCGI address must be host:port or unix:/path (got '%.200s')", addr);
        fcgi_pool_free(p);
        return NULL;
    }
    memcpy(p->host, addr, (size_t)(colon - addr));
    p->host[colon - addr] = '\0';
    p->port = atoi(colon + 1);
    return p;
}

void fcgi_pool_free(FcgiPool* p) {
    if (!p) return;
    for (int i = 0; p->w && i < p->n; i++) worker_kill(&p->w[i]);
#ifdef _WIN32
    if (p->job) CloseHandle(p->job);
#else
    if (p->spawner_on) {
        pthread_mutex_lock(&p->sp_mx);
        p->spawner_stop = true;
        pthread_cond_broadcast(&p->sp_cv);
        pthread_mutex_unlock(&p->sp_mx);
        pthread_join(p->spawner, NULL);
        pthread_mutex_destroy(&p->sp_mx);
        pthread_mutex_destroy(&p->sp_req_mx);
        pthread_cond_destroy(&p->sp_cv);
    }
    free(p->envp);
    for (int i = 0; p->w && i < p->n; i++) if (p->w[i].sock[0]) unlink(p->w[i].sock);
    if (p->sockdir[0]) rmdir(p->sockdir);
#endif
    mx_destroy(&p->mx);
    free(p->w);
    for (int i = 1; p->args && i < p->n_args; i++) free(p->args[i]);   // args[0] è exe
    free(p->args);
    free(p->cmd_ini);
    free(p->exe);
    free(p);
}

const char* fcgi_pool_describe(const FcgiPool* p) { return p ? p->desc : ""; }

int fcgi_request(FcgiPool* p, const FcgiParam* params, int nparams, const char* body, size_t body_len,
                 int timeout_ms, size_t max_out, JsonBuf* out, JsonBuf* errout, char* err, size_t errsz,
                 FcgiOnOutput on_output, void* ctx) {
    err[0] = '\0';
    if (!max_out) max_out = (size_t)256 << 20;
    if (p->external) {
        sock_t fd;
#ifndef _WIN32
        if (p->unix_sock) fd = connect_unix(p->host); else
#endif
        fd = connect_tcp(p->host, p->port);
        if (fd == BAD_SOCK) { snprintf(err, errsz, "cannot connect to PHP at %s", p->desc + 8); return 502; }
        if (timeout_ms > 0) set_timeouts(fd, timeout_ms);
        int r = fcgi_talk(fd, params, nparams, body, body_len, max_out, out, errout, err, errsz, on_output, ctx);
        sock_close(fd);
        return r;
    }

    // un processo libero (ognuno serve una richiesta alla volta)
    double t0 = now_ms();
    FcgiWorker* w = NULL;
    while (!w) {
        mx_lock(&p->mx);
        for (int i = 0; i < p->n && !w; i++) {
            FcgiWorker* c = &p->w[(p->next + i) % p->n];
            if (!c->busy) { c->busy = true; w = c; p->next = (int)(c - p->w + 1) % p->n; }
        }
        mx_unlock(&p->mx);
        if (w) break;
        if (now_ms() - t0 > BUSY_WAIT_MS) { snprintf(err, errsz, "all %d PHP processes are busy", p->n); return 503; }
        sleep_ms(2);
    }

    int result;
    sock_t fd = BAD_SOCK;
    double c0 = now_ms();
    bool restarted = false;
    for (;;) {                                         // connessione, riavviando il processo se è uscito
        if (!worker_alive(w)) {
            if (restarted && now_ms() - c0 > START_WAIT_MS) break;
            if (!worker_launch(p, w, err, errsz)) break;
            restarted = true;
            c0 = now_ms();
        }
        fd = worker_connect(w);
        if (fd != BAD_SOCK || now_ms() - c0 > START_WAIT_MS) break;
        sleep_ms(10);
    }
    if (fd == BAD_SOCK) {
        if (!err[0]) snprintf(err, errsz, "PHP (php-cgi) does not accept connections");
        result = 502;
    } else {
        if (timeout_ms > 0) set_timeouts(fd, timeout_ms);
        result = fcgi_talk(fd, params, nparams, body, body_len, max_out, out, errout, err, errsz, on_output, ctx);
        sock_close(fd);
        // tempo scaduto: il processo sta ancora eseguendo lo script, si riavvia
        if (result == 504 || result == 499) worker_kill(w);
    }
    mx_lock(&p->mx);
    w->busy = false;
    mx_unlock(&p->mx);
    return result;
}

#ifdef _WIN32
int sv_win_trusted_path(const char* path);       // src/platform/win_acl.c (CR-M8)
#define TRUSTED_LOCATION(p) sv_win_trusted_path(p)
#else
#define TRUSTED_LOCATION(p) 1
#endif

static bool is_file(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

bool fcgi_find_php_cgi(char* out, size_t outsz) {
    char exe_dir[1024] = "";
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe_dir, sizeof(exe_dir));
    if (n == 0 || n >= sizeof(exe_dir)) exe_dir[0] = '\0';
#else
    ssize_t n = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);
    exe_dir[n > 0 ? n : 0] = '\0';
#endif
    char* slash = strrchr(exe_dir, '/');
#ifdef _WIN32
    char* bs = strrchr(exe_dir, '\\');
    if (bs > slash) slash = bs;
#endif
    if (slash) *slash = '\0'; else exe_dir[0] = '\0';

    const char* env = getenv("SEGVAULT_PHP_CGI");
    if (env && is_file(env)) { snprintf(out, outsz, "%s", env); return true; }
    if (exe_dir[0]) {
        snprintf(out, outsz, "%s/php/" PHP_CGI_NAME, exe_dir);
        if (is_file(out)) return true;
    }
    // niente percorsi relativi alla cartella corrente (P2.10): né "php/php-cgi" né voci del PATH come "."
    // o vuote, che farebbero partire il php-cgi di chiunque possa scrivere nella cartella da cui si avvia
    const char* path = getenv("PATH");
    while (path && *path) {
        const char* e = strchr(path, PATH_SEP);
        size_t l = e ? (size_t)(e - path) : strlen(path);
#ifdef _WIN32
        bool absolute = l >= 3 && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
#else
        bool absolute = l >= 1 && path[0] == '/';
#endif
        if (absolute && l < 900) {
            snprintf(out, outsz, "%.*s/" PHP_CGI_NAME, (int)l, path);
            if (is_file(out) && TRUSTED_LOCATION(out)) return true;
        }
        path = e ? e + 1 : NULL;
    }
#ifdef _WIN32
    static const char* const common[] = { "C:\\php\\php-cgi.exe", "C:\\xampp\\php\\php-cgi.exe", "C:\\UniServerZ\\core\\php83\\php-cgi.exe" };
#else
    static const char* const common[] = { "/usr/bin/php-cgi", "/usr/local/bin/php-cgi", "/opt/homebrew/bin/php-cgi" };
#endif
    for (size_t i = 0; i < sizeof(common) / sizeof(common[0]); i++)
        if (is_file(common[i]) && TRUSTED_LOCATION(common[i])) { snprintf(out, outsz, "%s", common[i]); return true; }
    out[0] = '\0';
    return false;
}

// ── più versioni di PHP (P4.7) ─────────────────────────────────

static void php_dir_of(const char* php_cgi, char* dir, size_t n);
// "8.3", "8.3.12" all'inizio di t (cifre, punto, cifre[, punto, cifre]); quanti caratteri, 0 = nessuna
static size_t ver_token(const char* t, char* out, size_t outsz) {
    const char* p = t;
    if (!isdigit((unsigned char)*p)) return 0;
    while (isdigit((unsigned char)*p)) p++;
    if (*p != '.' || !isdigit((unsigned char)p[1])) return 0;
    p++;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '.' && isdigit((unsigned char)p[1])) { p++; while (isdigit((unsigned char)*p)) p++; }
    size_t n = (size_t)(p - t);
    if (n + 1 > outsz) return 0;
    memcpy(out, t, n);
    out[n] = '\0';
    return n;
}

bool fcgi_version_from_path(const char* php_cgi, char* out, size_t outsz) {
    if (!php_cgi || !outsz) return false;
    out[0] = '\0';
    char dir[1100];
    php_dir_of(php_cgi, dir, sizeof(dir));
    const char* base = php_cgi + strlen(dir);
    while (*base == '/' || *base == '\\') base++;
    // nel nome dell'eseguibile: php-cgi8.3, php-cgi83, php83-cgi
    for (const char* q = base; *q; q++) {
        if (!isdigit((unsigned char)*q)) continue;
        if (ver_token(q, out, outsz)) return true;
        if (isdigit((unsigned char)q[1]) && !isdigit((unsigned char)q[2]) && outsz >= 4) {   // "83" -> "8.3"
            out[0] = q[0]; out[1] = '.'; out[2] = q[1]; out[3] = '\0';
            return true;
        }
        break;
    }
    // nella cartella: .../php/8.3/, .../php-8.3.12-nts-Win32-vs16-x64/, .../php83/
    const char* sl = strrchr(dir, '/');
#ifdef _WIN32
    const char* bs = strrchr(dir, '\\');
    if (bs > sl) sl = bs;
#endif
    const char* d = sl ? sl + 1 : dir;
    for (const char* q = d; *q; q++) {
        if (!isdigit((unsigned char)*q)) continue;
        if (ver_token(q, out, outsz)) return true;
        if (isdigit((unsigned char)q[1]) && !isdigit((unsigned char)q[2]) && outsz >= 4 && (q == d || !isalnum((unsigned char)q[-1]) || q[-1] == 'p')) {
            out[0] = q[0]; out[1] = '.'; out[2] = q[1]; out[3] = '\0';
            return true;
        }
        break;
    }
    out[0] = '\0';
    return false;
}

bool fcgi_version_match(const char* want, const char* have) {
    if (!want || !have || !*want || !*have) return false;
    char w[24], h[24];
    if (!ver_token(want, w, sizeof(w)) || !ver_token(have, h, sizeof(h))) return false;
    // confronto di maggiore.minore
    const char* wd = strchr(w, '.');
    const char* hd = strchr(h, '.');
    size_t wl = strcspn(wd + 1, "."), hl = strcspn(hd + 1, ".");
    return (size_t)(wd - w) == (size_t)(hd - h) && !memcmp(w, h, (size_t)(wd - w)) && wl == hl && !memcmp(wd + 1, hd + 1, wl);
}

static int ver_cmp(const char* a, const char* b) {           // per numeri: 8.10 dopo 8.9
    while (*a || *b) {
        long x = strtol(a, (char**)&a, 10), y = strtol(b, (char**)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if (!*a && !*b) break;
        if (!*a) return -1;
        if (!*b) return 1;
    }
    return 0;
}

static int php_ver_add(FcgiPhpVersion* out, int n, int max, const char* ver, const char* path) {
    for (int i = 0; i < n; i++) if (fcgi_version_match(ver, out[i].version)) return n;   // una per versione: la prima trovata
    if (n >= max) return n;
    snprintf(out[n].version, sizeof(out[n].version), "%s", ver);
    snprintf(out[n].path, sizeof(out[n].path), "%s", path);
    return n + 1;
}

int fcgi_find_php_versions(FcgiPhpVersion* out, int max) {
    int n = 0;
    char base[1024] = "";
    const char* env = getenv("SEGVAULT_PHP_DIR");
    if (env && *env) snprintf(base, sizeof(base), "%s", env);
    else {
        char exe[1024] = "";
#ifdef _WIN32
        DWORD k = GetModuleFileNameA(NULL, exe, sizeof(exe));
        if (k == 0 || k >= sizeof(exe)) exe[0] = '\0';
#else
        ssize_t k = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        exe[k > 0 ? k : 0] = '\0';
#endif
        if (exe[0]) {
            char d[1024];
            php_dir_of(exe, d, sizeof(d));
            snprintf(base, sizeof(base), "%.1000s/php", d);
        }
    }
    // php/<versione>/php-cgi
    DIR* dd = base[0] ? opendir(base) : NULL;
    struct dirent* e;
    while (dd && (e = readdir(dd))) {
        if (e->d_name[0] == '.') continue;
        char p[1100], ver[24];
        snprintf(p, sizeof(p), "%.900s/%.150s/" PHP_CGI_NAME, base, e->d_name);
        if (!is_file(p) || !TRUSTED_LOCATION(p) || !fcgi_version_from_path(p, ver, sizeof(ver))) continue;
        n = php_ver_add(out, n, max, ver, p);
    }
    if (dd) closedir(dd);
#ifndef _WIN32
    // sul PATH: php-cgi con la versione nel nome (assoluti soltanto, come fcgi_find_php_cgi)
    const char* path = getenv("PATH");
    while (path && *path) {
        const char* sep = strchr(path, PATH_SEP);
        size_t l = sep ? (size_t)(sep - path) : strlen(path);
        if (l >= 1 && path[0] == '/' && l < 900) {
            char dir[1000];
            snprintf(dir, sizeof(dir), "%.*s", (int)l, path);
            DIR* pd = opendir(dir);
            while (pd && (e = readdir(pd))) {
                const char* nm = e->d_name;
                bool cgi = (!strncmp(nm, "php-cgi", 7) && isdigit((unsigned char)nm[7])) ||           // php-cgi8.3, php-cgi83
                           (!strncmp(nm, "php", 3) && isdigit((unsigned char)nm[3]) && !strcmp(nm + strcspn(nm, "-"), "-cgi"));   // php83-cgi
                if (!cgi) continue;
                char p[1300], ver[24];
                snprintf(p, sizeof(p), "%s/%.250s", dir, nm);
                if (is_file(p) && fcgi_version_from_path(p, ver, sizeof(ver))) n = php_ver_add(out, n, max, ver, p);
            }
            if (pd) closedir(pd);
        }
        path = sep ? sep + 1 : NULL;
    }
#endif
    // la più recente prima
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && ver_cmp(out[j - 1].version, out[j].version) < 0; j--) {
            FcgiPhpVersion t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return n;
}

// ── PHP senza configurazione ────────────────────────────────────

static const char* const ZC_EXT[] = { "mysqli", "pdo_mysql", "openssl", "mbstring", "curl", "fileinfo", "gd", "intl",
                                      "zip", "exif", "sodium", "sqlite3", "pdo_sqlite", "bz2", "gettext", "xsl", "ftp" };

static void php_dir_of(const char* php_cgi, char* dir, size_t n) {
    snprintf(dir, n, "%s", php_cgi);
    char* sl = strrchr(dir, '/');
#ifdef _WIN32
    char* bs = strrchr(dir, '\\');
    if (bs > sl) sl = bs;
#endif
    if (sl) *sl = '\0'; else snprintf(dir, n, ".");
}

// file dell'estensione nella cartella ext ("php_mysqli.dll" su Windows, "mysqli.so" altrove)
static bool ext_present(const char* extdir, const char* name) {
    char p[1600];
    snprintf(p, sizeof(p), "%s/php_%s.dll", extdir, name);
    if (is_file(p)) return true;
    snprintf(p, sizeof(p), "%s/%s.so", extdir, name);
    return is_file(p);
}

int fcgi_zero_config(const char* php_cgi, char out[][1400], int max) {
    char dir[1100], ini[1200], ext[1200];
    php_dir_of(php_cgi, dir, sizeof(dir));
    snprintf(ini, sizeof(ini), "%s/php.ini", dir);
    snprintf(ext, sizeof(ext), "%s/ext", dir);
    struct stat st;
    if (is_file(ini) || stat(ext, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) return 0;
    int n = 0;
    if (n < max) snprintf(out[n++], 1400, "extension_dir=%s", ext);
    for (size_t i = 0; i < sizeof(ZC_EXT) / sizeof(ZC_EXT[0]) && n < max; i++)
        if (ext_present(ext, ZC_EXT[i])) snprintf(out[n++], 1400, "extension=%s", ZC_EXT[i]);
    static const char* const DEV[] = { "display_errors=On", "error_reporting=E_ALL", "memory_limit=512M", "upload_max_filesize=256M",
                                       "post_max_size=256M", "max_execution_time=300", "date.timezone=UTC", "opcache.enable=1",
                                       "opcache.validate_timestamps=1", "opcache.revalidate_freq=0" };
    for (size_t i = 0; i < sizeof(DEV) / sizeof(DEV[0]) && n < max; i++) snprintf(out[n++], 1400, "%s", DEV[i]);
    if (n < max && ext_present(ext, "opcache")) snprintf(out[n++], 1400, "zend_extension=opcache");
    return n;
}

// ── Xdebug (P4.8) ───────────────────────────────────────────────

#ifndef _WIN32
// php-cgi [-d ...] [-d extra] -m elenca un modulo chiamato name? (al più 5 s, poi il processo viene fermato)
static bool php_lists_module(const char* exe, const char* const* ini, int n_ini, const char* extra, const char* name) {
    char* argv[2 * 40 + 4];
    int na = 0;
    argv[na++] = (char*)exe;
    for (int i = 0; i < n_ini && na < 2 * 38; i++) { argv[na++] = "-d"; argv[na++] = (char*)ini[i]; }
    if (extra) { argv[na++] = "-d"; argv[na++] = (char*)extra; }
    argv[na++] = "-m";
    argv[na] = NULL;
    int pfd[2];
    if (pipe(pfd) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return false; }
    if (pid == 0) {                                     // (solo chiamate sicure dopo fork)
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
        dup2(pfd[1], 1);
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
            for (int fd = 3; fd < 1024; fd++) close(fd);
        execve(exe, argv, environ);
        _exit(127);
    }
    close(pfd[1]);
    char out[16384];
    size_t len = 0;
    double t0 = (double)time(NULL);
    for (;;) {
        struct pollfd pf = { pfd[0], POLLIN, 0 };
        int r = poll(&pf, 1, 500);
        if (r < 0 && errno == EINTR) continue;
        if (r > 0) {
            ssize_t g = read(pfd[0], out + len, sizeof(out) - 1 - len);
            if (g <= 0) break;
            len += (size_t)g;
            if (len >= sizeof(out) - 1) break;
        } else if ((double)time(NULL) - t0 > 5) break;
    }
    close(pfd[0]);
    out[len] = '\0';
    int st;
    if (waitpid(pid, &st, WNOHANG) == 0) {               // ancora vivo (fermo o con troppa uscita)
        for (int i = 0; i < 50 && waitpid(pid, &st, WNOHANG) == 0; i++) sleep_ms(10);
        if (waitpid(pid, &st, WNOHANG) == 0) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
    }
    size_t nl = strlen(name);
    for (char* l = out; *l; ) {                         // una riga uguale al nome (Xdebug è sotto [Zend Modules])
        size_t k = strcspn(l, "\r\n");
        if (k == nl && !strncasecmp(l, name, nl)) return true;
        l += k;
        while (*l == '\r' || *l == '\n') l++;
    }
    return false;
}
#endif

// driver MySQL di un PHP di sistema presenti ma spenti nel suo php.ini (Arch, Fedora: ";extension=pdo_mysql"): le righe
// "extension=..." che li caricano, in out (max righe da 32). Il risultato resta in memoria per eseguibile (php-cgi -m
// costa ~30 ms). Windows: lo zip di PHP li accende già fcgi_zero_config
int fcgi_db_exts(const char* php_cgi, char out[][32], int max) {
#ifdef _WIN32
    (void)php_cgi; (void)out; (void)max;
    return 0;
#else
    static const char* const EXT[2] = { "mysqli", "pdo_mysql" };
    static fc_mutex mx = PTHREAD_MUTEX_INITIALIZER;
    static struct { char exe[1024]; long long stamp; unsigned mask; } cache[8];
    static int ncache, next;
    if (!php_cgi || !php_cgi[0]) return 0;
    // la risposta cambia se cambiano l'eseguibile o il suo php.ini (driver accesi a mano dopo): nella chiave le date
    struct stat st;
    long long stamp = stat(php_cgi, &st) == 0 ? (long long)st.st_mtime : 0;
    char ini[1200];
    if (fcgi_php_ini(php_cgi, false, ini, sizeof(ini)) && stat(ini, &st) == 0) stamp = stamp * 31 + (long long)st.st_mtime;
    unsigned mask = 0;
    bool found = false;
    pthread_mutex_lock(&mx);
    for (int i = 0; i < ncache && !found; i++)
        if (!strcmp(cache[i].exe, php_cgi) && cache[i].stamp == stamp) { mask = cache[i].mask; found = true; }
    pthread_mutex_unlock(&mx);
    if (!found) {
        for (int k = 0; k < 2; k++) {
            char line[32];
            snprintf(line, sizeof(line), "extension=%s", EXT[k]);
            if (!php_lists_module(php_cgi, NULL, 0, NULL, EXT[k]) && php_lists_module(php_cgi, NULL, 0, line, EXT[k])) mask |= 1u << k;
        }
        pthread_mutex_lock(&mx);
        int slot = ncache < 8 ? ncache++ : next++ % 8;
        snprintf(cache[slot].exe, sizeof(cache[0].exe), "%s", php_cgi);
        cache[slot].stamp = stamp;
        cache[slot].mask = mask;
        pthread_mutex_unlock(&mx);
    }
    int n = 0;
    for (int k = 0; k < 2 && n < max; k++) if (mask & (1u << k)) snprintf(out[n++], 32, "extension=%s", EXT[k]);
    return n;
#endif
}

bool fcgi_xdebug_find(const char* php_cgi, const char* const* ini, int n_ini, char* zend, size_t zn) {
    zend[0] = '\0';
    if (!php_cgi || !php_cgi[0]) return false;
    char dir[1100], ext[1200];
    php_dir_of(php_cgi, dir, sizeof(dir));
    snprintf(ext, sizeof(ext), "%s/ext", dir);
    // lo zip di PHP per Windows: la DLL scaricata da xdebug.org ha la versione nel nome (php_xdebug-3.4.1-8.3-...dll)
    DIR* d = opendir(ext);
    struct dirent* e;
    while (d && (e = readdir(d))) {
        const char* nm = e->d_name;
        size_t l = strlen(nm);
        bool dll = !strncasecmp(nm, "php_xdebug", 10) && l > 14 && !strcasecmp(nm + l - 4, ".dll");
        if (!dll && strcmp(nm, "xdebug.so")) continue;
        char p[1500];
        snprintf(p, sizeof(p), "%s/%s", ext, nm);
        if (!is_file(p)) continue;
        snprintf(zend, zn, "zend_extension=%s", p);
        break;
    }
    if (d) closedir(d);
    if (zend[0]) return true;
#ifdef _WIN32
    (void)ini; (void)n_ini;
    return false;
#else
    // PHP di sistema: la cartella delle estensioni è quella della distribuzione, e un pacchetto (php8.3-xdebug)
    // può caricarlo già da conf.d. Lo dice php-cgi stesso
    if (php_lists_module(php_cgi, ini, n_ini, NULL, "Xdebug")) return true;
    if (php_lists_module(php_cgi, ini, n_ini, "zend_extension=xdebug", "Xdebug")) { snprintf(zend, zn, "zend_extension=xdebug"); return true; }
    return false;
#endif
}

bool fcgi_php_ini(const char* php_cgi, bool create, char* path, size_t pathsz) {
    char dir[1100], ext[1200];
    php_dir_of(php_cgi, dir, sizeof(dir));
    snprintf(path, pathsz, "%s/php.ini", dir);
    if (is_file(path)) return true;
#ifndef _WIN32
    // PHP di sistema (Linux, macOS): il php.ini è quello della distribuzione, non accanto all'eseguibile
    static const char* const SYS[] = { "/etc/php/php.ini", "/etc/php.ini", "/usr/local/etc/php/php.ini", "/opt/homebrew/etc/php/php.ini" };
    for (size_t i = 0; i < sizeof(SYS) / sizeof(SYS[0]); i++)
        if (is_file(SYS[i])) { snprintf(path, pathsz, "%s", SYS[i]); return true; }
#endif
    if (!create) return false;
    char src[1200];
    snprintf(src, sizeof(src), "%s/php.ini-development", dir);
    snprintf(ext, sizeof(ext), "%s/ext", dir);
    FILE* out = fopen(path, "wb" SV_FE);
    if (!out) return false;
    FILE* in = fopen(src, "rb" SV_FE);
    if (in) {                                    // copia, con le estensioni presenti attive
        char line[4096];
        while (fgets(line, sizeof(line), in)) {
            bool on = false;
            if (!strncmp(line, ";extension=", 11)) {
                char nm[64];
                snprintf(nm, sizeof(nm), "%.60s", line + 11);
                nm[strcspn(nm, "\r\n ")] = '\0';
                for (size_t i = 0; i < sizeof(ZC_EXT) / sizeof(ZC_EXT[0]); i++)
                    if (!strcmp(nm, ZC_EXT[i]) && ext_present(ext, nm)) on = true;
            }
            if (!strncmp(line, ";extension_dir = \"ext\"", 22)) { fputs("extension_dir = \"ext\"\n", out); continue; }
            fputs(on ? line + 1 : line, out);
        }
        fclose(in);
    } else {
        fputs("; php.ini created by SegVault\n[PHP]\nextension_dir = \"ext\"\n", out);
        for (size_t i = 0; i < sizeof(ZC_EXT) / sizeof(ZC_EXT[0]); i++)
            if (ext_present(ext, ZC_EXT[i])) fprintf(out, "extension=%s\n", ZC_EXT[i]);
        fputs("display_errors = On\nerror_reporting = E_ALL\nmemory_limit = 512M\nupload_max_filesize = 256M\n"
              "post_max_size = 256M\nmax_execution_time = 300\ndate.timezone = UTC\n", out);
    }
    fclose(out);
    return true;
}
