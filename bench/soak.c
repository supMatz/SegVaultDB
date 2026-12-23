// P3.15: prova di durata e di scala sul protocollo MySQL, con arresti brutali.
//   ./bench_soak SERVER DATA_DIR [--minutes M] [--rows N] [--idle K] [--kill-min S] [--kill-max S] [--csv FILE]
//                [--port P] [--http P] [--cache MB] [--seed X] [--mix X,I,R,S,D]  (thread per tipo, default 8,8,12,1,1)
// SERVER = "-": server già avviato da altri sulla porta (senza SIGKILL; per la diagnosi con un debugger).
// Avvia segvault-server (synchronous = FULL) su DATA_DIR, lo riempie (una tabella grande di N righe), poi per M minuti:
// trasferimenti fra conti in transazione, inserimenti numerati per client, letture (join, ordinamenti, intervalli,
// scansioni intere), una DDL ogni tanto e K connessioni quasi ferme (come i pool di PHP). Ogni kill-min..kill-max secondi
// il server riceve SIGKILL, ripart e, prima di riprendere, si controllano gli invarianti:
//   - la somma dei saldi non cambia mai (atomicità; anche letta durante il carico: nessuna lettura vede metà trasferimento)
//   - per ogni client gli inserimenti confermati ci sono tutti e senza buchi (durabilità di synchronous = FULL): il
//     massimo è l'ultimo confermato, o quello in volo al momento del SIGKILL
//   - gli indici dicono le stesse righe della tabella
// Ogni 10 s una riga di CSV: tempo, RSS e file del server, operazioni / errori / p50 / p99 per tipo. Uscita 1 se un
// invariante non vale.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "myclient.h"

extern char** environ;

#define NACCT     1000
#define ACCT_BAL  1000
#define NSIDE     50000
#define MAXT      64

static const char* g_server;
static const char* g_dir;
static int g_port = 24306, g_http = 24484, g_cache = 256;
static long g_rows = 2000000;
static int g_idle = 160;
static int g_read_kind = -1;                              // --read-kind: un solo tipo di lettura (diagnosi)
static int g_mix[5] = { 8, 8, 12, 1, 1 };                 // trasferimenti, inserimenti, letture, scansione lunga, DDL
static double g_minutes = 20, g_kmin = 45, g_kmax = 120;
static FILE* g_csv;
static pid_t g_pid;
static atomic_int g_stop, g_pause, g_parked;
static int g_nworkers;
static atomic_long g_anomalies;

enum { K_XFER, K_INS, K_READ, K_JOIN, K_RANGE, K_SCAN, K_TOP, K_SUM, K_DDL, K_IDLE, NK };
static const char* KNAME[NK] = { "xfer", "insert", "read", "join", "range", "scan", "topn", "sum", "ddl", "idle" };
typedef struct {
    pthread_mutex_t mx;
    long ops, errs, conflicts;           // conflicts: 1213 / 1205, ritentati (non sono errori del motore)
    double* lat;
    int nlat, caplat;
} Stat;
static Stat g_st[NK];

static uint64_t rnd_next(uint64_t* s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void stat_add(int k, double ms, int rc) {
    Stat* s = &g_st[k];
    pthread_mutex_lock(&s->mx);
    if (rc == 0) {
        s->ops++;
        if (s->nlat < s->caplat) s->lat[s->nlat++] = ms;
    } else if (rc == 1213 || rc == 1205) s->conflicts++;
    else if (rc > 0) s->errs++;
    pthread_mutex_unlock(&s->mx);
}

static void anomaly(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void anomaly(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char b[600];
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    long n = atomic_fetch_add(&g_anomalies, 1) + 1;
    if (n <= 50) fprintf(stderr, "ANOMALY: %s\n", b);
}

// ── server ──
static bool port_up(int port) {
    My m = { -1, 0 };
    m.fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = m.fd >= 0 && connect(m.fd, (struct sockaddr*)&a, sizeof(a)) == 0;
    my_close(&m);
    return ok;
}
static bool server_start(double* took) {
    if (!strcmp(g_server, "-")) { if (took) *took = 0; return port_up(g_port); }   // server avviato da altri (diagnosi)
    char port[16], http[16], cache[16], logp[700];
    snprintf(port, sizeof(port), "%d", g_port);
    snprintf(http, sizeof(http), "%d", g_http);
    snprintf(cache, sizeof(cache), "%d", g_cache);
    snprintf(logp, sizeof(logp), "%s.server.log", g_dir);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, logp, O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    char* argv[] = { (char*)g_server, "--open", "--quiet", "--port", http, "--mysql-port", port, "--synchronous", "FULL",
                     "--cache-size", cache, "--max-connections", "1000", (char*)g_dir, NULL };
    double t0 = now_ms();
    int rc = posix_spawn(&g_pid, g_server, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { fprintf(stderr, "cannot start %s: %s\n", g_server, strerror(rc)); return false; }
    for (int i = 0; i < 6000; i++) {                         // il recupero dopo un SIGKILL può durare
        if (port_up(g_port)) { if (took) *took = now_ms() - t0; return true; }
        int st;
        if (waitpid(g_pid, &st, WNOHANG) == g_pid) { fprintf(stderr, "server exited during start (see %s)\n", logp); return false; }
        usleep(10000);
    }
    fprintf(stderr, "server did not open port %d in 60 s\n", g_port);
    return false;
}
static void server_kill(void) {
    if (!strcmp(g_server, "-")) return;
    kill(g_pid, SIGKILL);
    int st;
    waitpid(g_pid, &st, 0);
}
static long rss_kb(void) {
    char p[64], line[256];
    snprintf(p, sizeof(p), "/proc/%d/status", (int)g_pid);
    FILE* f = fopen(p, "r");
    long v = -1;
    while (f && fgets(line, sizeof(line), f)) if (!strncmp(line, "VmRSS:", 6)) v = atol(line + 6);
    if (f) fclose(f);
    return v;
}
static long dir_kb(const char* d, int depth) {
    DIR* dd = opendir(d);
    if (!dd) return 0;
    long kb = 0;
    struct dirent* e;
    while ((e = readdir(dd))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[1200];
        snprintf(p, sizeof(p), "%s/%s", d, e->d_name);
        struct stat st;
        if (lstat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode) && depth < 3) kb += dir_kb(p, depth + 1);
        else kb += (long)st.st_blocks / 2;
    }
    closedir(dd);
    return kb;
}

// ── lavoratori ──
typedef struct { int id, kind; uint64_t rng; My m; long acked, inflight; atomic_bool login; } Worker;
static Worker g_w[MAXT];
static My* g_idle_m;                                      // le connessioni del filo quasi fermo

static bool w_connect(Worker* w) {
    for (;;) {
        if (atomic_load(&g_stop)) return false;
        if (atomic_load(&g_pause)) return false;
        atomic_store(&w->login, true);
        bool ok = connect_login(&w->m, g_port, "soak");
        atomic_store(&w->login, false);
        if (ok) return true;
        my_close(&w->m);
        usleep(50000);
    }
}
// fermo durante SIGKILL / riavvio / controlli: connessione chiusa, si riprende quando g_pause torna 0
static void w_park(Worker* w) {
    my_close(&w->m);
    atomic_fetch_add(&g_parked, 1);
    while (atomic_load(&g_pause) && !atomic_load(&g_stop)) usleep(20000);
    atomic_fetch_sub(&g_parked, 1);
}
static int timed(Worker* w, int kind, const char* sql, char out[][64], int nc, long* rows) {
    double t0 = now_ms();
    int rc = myq(&w->m, sql, out, nc, rows);
    if (rc >= 0) stat_add(kind, now_ms() - t0, rc);
    return rc;
}

static void do_xfer(Worker* w) {
    int a = (int)(rnd_next(&w->rng) % NACCT), b = (int)(rnd_next(&w->rng) % NACCT);
    if (a == b) return;
    if (a > b) { int t = a; a = b; b = t; }                  // sempre nello stesso ordine: pochi deadlock
    long amt = (long)(rnd_next(&w->rng) % 50) + 1;
    if (rnd_next(&w->rng) & 1) amt = -amt;
    char q[200];
    double t0 = now_ms();
    int rc = myq(&w->m, "START TRANSACTION", NULL, 0, NULL);
    if (rc == 0) { snprintf(q, sizeof(q), "UPDATE acct SET bal = bal - %ld WHERE id = %d", amt, a); rc = myq(&w->m, q, NULL, 0, NULL); }
    if (rc == 0) { snprintf(q, sizeof(q), "UPDATE acct SET bal = bal + %ld WHERE id = %d", amt, b); rc = myq(&w->m, q, NULL, 0, NULL); }
    if (rc == 0) rc = myq(&w->m, "COMMIT", NULL, 0, NULL);
    else if (rc > 0) myq(&w->m, "ROLLBACK", NULL, 0, NULL);
    if (rc >= 0) stat_add(K_XFER, now_ms() - t0, rc);
}
static void do_insert(Worker* w) {
    char q[300];
    long seq = w->acked + 1;
    w->inflight = seq;
    snprintf(q, sizeof(q), "INSERT INTO ledger (cid, seq, payload) VALUES (%d, %ld, REPEAT('p', %ld))", w->id, seq, 20 + seq % 150);
    int rc = timed(w, K_INS, q, NULL, 0, NULL);
    if (rc == 0) { w->acked = seq; w->inflight = 0; }
    else if (rc == 1062) anomaly("client %d: duplicate seq %ld (the verification said %ld was the last)", w->id, seq, w->acked);
    else if (rc > 0) w->inflight = 0;                         // rifiutato: non scritto
    if (rc == 0 && seq % 7 == 0) {                            // ogni tanto una modifica di una riga già scritta
        snprintf(q, sizeof(q), "UPDATE ledger SET payload = CONCAT(payload, 'u') WHERE cid = %d AND seq = %ld", w->id, 1 + (long)(rnd_next(&w->rng) % (uint64_t)seq));
        timed(w, K_INS, q, NULL, 0, NULL);
    }
}
static void do_read(Worker* w) {
    char q[400], out[4][64];
    long rows;
    int pick = (int)(rnd_next(&w->rng) % 100);
    if (g_read_kind >= 0) { static const int at[] = { 0, 40, 60, 88, 93, 98 }; pick = at[g_read_kind % 6]; }
    int c = (int)(rnd_next(&w->rng) % 8);
    long lo = (long)(rnd_next(&w->rng) % (uint64_t)(g_rows > 200 ? g_rows - 200 : 1));
    if (pick < 35) { snprintf(q, sizeof(q), "SELECT id, seq, payload FROM ledger WHERE cid = %d ORDER BY seq DESC LIMIT 10", c); timed(w, K_READ, q, NULL, 0, &rows); }
    else if (pick < 55) { snprintf(q, sizeof(q), "SELECT a.id, a.bal, COUNT(l.id) FROM acct a LEFT JOIN ledger l ON l.cid = a.id WHERE a.id < 8 GROUP BY a.id, a.bal ORDER BY 3 DESC LIMIT 5"); timed(w, K_JOIN, q, NULL, 0, &rows); }
    else if (pick < 85) { snprintf(q, sizeof(q), "SELECT id, v, pad FROM big WHERE id BETWEEN %ld AND %ld", lo, lo + 100); timed(w, K_RANGE, q, NULL, 0, &rows); }
    else if (pick < 92) {                                     // somma dei saldi letta durante i trasferimenti
        int rc = timed(w, K_SUM, "SELECT SUM(bal), COUNT(*) FROM acct", out, 2, &rows);
        if (rc == 0 && (atol(out[0]) != (long)NACCT * ACCT_BAL || atol(out[1]) != NACCT))
            anomaly("live read: SUM(bal) = %s, COUNT = %s (expected %ld, %d): a statement saw half a transfer", out[0], out[1], (long)NACCT * ACCT_BAL, NACCT);
    } else if (pick < 97) { snprintf(q, sizeof(q), "SELECT id, v FROM big ORDER BY v DESC LIMIT 10"); timed(w, K_TOP, q, NULL, 0, &rows); }
    else { snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(v) FROM big WHERE g = %d", (int)(lo % 1000)); timed(w, K_SCAN, q, NULL, 0, &rows); }
}
static void do_ddl(Worker* w, int step) {
    const char* qs[] = { "CREATE INDEX side_p ON side (p)", "UPDATE side SET p = p + 1 WHERE id < 2000",
                         "DROP INDEX side_p ON side", "ALTER TABLE side ADD COLUMN extra INT DEFAULT 7",
                         "ALTER TABLE side DROP COLUMN extra" };
    int rc = timed(w, K_DDL, qs[step % 5], NULL, 0, NULL);
    // dopo un SIGKILL a metà, la DDL può essere già fatta (indice / colonna esistente o mancante): non è un errore
    if (rc > 0 && rc != 1061 && rc != 1091 && rc != 1060 && rc != 1054) anomaly("ddl '%s' failed with %d", qs[step % 5], rc);
}

static void* worker_main(void* arg) {
    Worker* w = arg;
    int ddl_step = 0;
    double next_ddl = now_ms() + 20000;
    w->m.fd = -1;
    while (!atomic_load(&g_stop)) {
        if (atomic_load(&g_pause)) { w_park(w); continue; }
        if (w->m.fd < 0 && !w_connect(w)) continue;
        int before = w->m.fd;
        switch (w->kind) {
            case K_XFER: do_xfer(w); break;
            case K_INS:  do_insert(w); break;
            case K_READ: do_read(w); break;
            case K_SCAN: { long r; timed(w, K_SCAN, "SELECT COUNT(*), SUM(v), MAX(pad) FROM big WHERE pad <> 'x'", NULL, 0, &r); usleep(2000000); break; }
            case K_DDL:
                if (now_ms() >= next_ddl) { do_ddl(w, ddl_step++); next_ddl = now_ms() + 20000; }
                else usleep(200000);
                break;
        }
        (void)before;
        // connessione persa (SIGKILL): si chiude e si riprova; il controllo dopo il riavvio decide cosa è rimasto
        uint8_t probe;
        if (w->m.fd >= 0 && recv(w->m.fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT) == 0) my_close(&w->m);
    }
    my_close(&w->m);
    return NULL;
}

static bool wait_parked(int ms) {
    for (; ms > 0 && atomic_load(&g_parked) < g_nworkers + 1; ms -= 10) usleep(10000);
    return atomic_load(&g_parked) >= g_nworkers + 1;
}
static void unstick(const char* who, int fd, bool login) {
    struct tcp_info ti = { 0 };
    socklen_t n = sizeof(ti);
    if (fd < 0 || getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &n) != 0) return;
    fprintf(stderr, "stuck client: %s, %s, TCP state %d, nothing received for %u ms\n", who, login ? "logging in" : "in a query",
            ti.tcpi_state, ti.tcpi_last_data_recv);
    shutdown(fd, SHUT_RDWR);
}
// solo a server morto: chi aspetta ancora una risposta non l'avrà mai (in CI 3 client su 15 sono rimasti così)
static void park_dead(void) {
    if (wait_parked(5000)) return;
    for (int i = 0; i < g_nworkers; i++) unstick(KNAME[g_w[i].kind], g_w[i].m.fd, atomic_load(&g_w[i].login));
    for (int i = 0; i < g_idle && g_idle_m; i++) unstick("idle", g_idle_m[i].fd, false);
    if (!wait_parked(30000)) fprintf(stderr, "warning: only %d of %d workers parked\n", atomic_load(&g_parked), g_nworkers + 1);
}

// connessioni quasi ferme: una SELECT 1 ogni tanto su ognuna, a turno (pool di PHP, IDE, worker in attesa)
static void* idle_main(void* arg) {
    (void)arg;
    My* m = calloc((size_t)(g_idle ? g_idle : 1), sizeof(My));
    for (int i = 0; i < g_idle; i++) m[i].fd = -1;
    g_idle_m = m;
    int i = 0;
    while (!atomic_load(&g_stop)) {
        if (atomic_load(&g_pause)) {
            for (int k = 0; k < g_idle; k++) my_close(&m[k]);
            atomic_fetch_add(&g_parked, 1);
            while (atomic_load(&g_pause) && !atomic_load(&g_stop)) usleep(20000);
            atomic_fetch_sub(&g_parked, 1);
            continue;
        }
        if (g_idle == 0) { usleep(100000); continue; }
        My* c = &m[i % g_idle];
        i++;
        if (c->fd < 0 && !connect_login(c, g_port, "soak")) { my_close(c); usleep(20000); continue; }
        double t0 = now_ms();
        int rc = myq(c, "SELECT 1", NULL, 0, NULL);
        if (rc < 0) my_close(c);
        else stat_add(K_IDLE, now_ms() - t0, rc);
        usleep(i % g_idle == 0 ? 20000 : 2000);
    }
    for (int k = 0; k < g_idle; k++) my_close(&m[k]);
    free(m);
    return NULL;
}

// ── preparazione e controlli ──
static bool exec_ok(My* m, const char* sql) {
    int rc = myq(m, sql, NULL, 0, NULL);
    if (rc != 0) fprintf(stderr, "setup: '%.120s' -> %d\n", sql, rc);
    return rc == 0;
}
static bool setup(void) {
    My m = { -1, 0 };
    if (!connect_login(&m, g_port, NULL)) return false;
    bool ok = exec_ok(&m, "CREATE DATABASE soak") && exec_ok(&m, "USE soak") &&
              exec_ok(&m, "CREATE TABLE acct (id INT PRIMARY KEY, bal BIGINT NOT NULL)") &&
              exec_ok(&m, "CREATE TABLE ledger (id BIGINT AUTO_INCREMENT PRIMARY KEY, cid INT NOT NULL, seq INT NOT NULL, payload VARCHAR(200), KEY lc (cid), UNIQUE KEY lcs (cid, seq))") &&
              exec_ok(&m, "CREATE TABLE big (id INT PRIMARY KEY, g INT, v INT, pad VARCHAR(100))") &&
              exec_ok(&m, "CREATE TABLE side (id INT PRIMARY KEY, p INT)");
    size_t cap = 1 << 20;
    char* q = malloc(cap);
    for (int i = 0; ok && i < NACCT; i += 500) {
        size_t k = (size_t)snprintf(q, cap, "INSERT INTO acct VALUES ");
        for (int j = i; j < i + 500; j++) k += (size_t)snprintf(q + k, cap - k, "%s(%d,%d)", j > i ? "," : "", j, ACCT_BAL);
        ok = exec_ok(&m, q);
    }
    for (int i = 0; ok && i < NSIDE; i += 5000) {
        size_t k = (size_t)snprintf(q, cap, "INSERT INTO side VALUES ");
        for (int j = i; j < i + 5000; j++) k += (size_t)snprintf(q + k, cap - k, "%s(%d,%d)", j > i ? "," : "", j, j % 977);
        ok = exec_ok(&m, q);
    }
    uint64_t r = 99;
    double t0 = now_ms();
    for (long i = 0; ok && i < g_rows; i += 2000) {
        size_t k = (size_t)snprintf(q, cap, "INSERT INTO big VALUES ");
        for (long j = i; j < i + 2000 && j < g_rows; j++)
            k += (size_t)snprintf(q + k, cap - k, "%s(%ld,%ld,%ld,'pad%07ldxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx')", j > i ? "," : "", j, j % 1000,
                                  (long)(rnd_next(&r) % 1000000000), (long)(rnd_next(&r) % 10000000));
        ok = exec_ok(&m, q);
        if (i % 200000 == 0 && i) fprintf(stderr, "  big: %ld rows (%.0f s)\n", i, (now_ms() - t0) / 1000);
    }
    free(q);
    my_close(&m);
    return ok;
}

static int g_ninserters;
static bool verify(int round) {
    My m = { -1, 0 };
    if (!connect_login(&m, g_port, "soak")) { anomaly("round %d: cannot log in after the restart", round); return false; }
    char out[4][64];
    long rows;
    int rc = myq(&m, "SELECT SUM(bal), COUNT(*) FROM acct", out, 2, &rows);
    if (rc != 0 || atol(out[0]) != (long)NACCT * ACCT_BAL || atol(out[1]) != NACCT)
        anomaly("round %d: after recovery SUM(bal) = %s, COUNT = %s (rc %d): a transfer was half applied", round, out[0], out[1], rc);
    for (int i = 0; i < g_nworkers; i++) {
        Worker* w = &g_w[i];
        if (w->kind != K_INS) continue;
        char q[200];
        snprintf(q, sizeof(q), "SELECT COUNT(*), COALESCE(MAX(seq), 0) FROM ledger WHERE cid = %d", w->id);
        rc = myq(&m, q, out, 2, &rows);
        long cnt = atol(out[0]), mx = atol(out[1]);
        if (rc != 0) { anomaly("round %d: client %d count failed (%d)", round, w->id, rc); continue; }
        if (mx != w->acked && !(w->inflight && mx == w->inflight))
            anomaly("round %d: client %d: last row %ld, acknowledged %ld (in flight %ld): %s", round, w->id, mx, w->acked, w->inflight,
                    mx < w->acked ? "an acknowledged commit was lost" : "a row nobody wrote");
        if (cnt != mx) anomaly("round %d: client %d: %ld rows but last seq %ld: holes", round, w->id, cnt, mx);
        // la stessa domanda senza l'indice (scansione): stesse righe
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM ledger WHERE cid + 0 = %d", w->id);
        if (myq(&m, q, out, 1, &rows) == 0 && atol(out[0]) != cnt)
            anomaly("round %d: client %d: index says %ld rows, table scan %s", round, w->id, cnt, out[0]);
        w->acked = mx;
        w->inflight = 0;
    }
    rc = myq(&m, "SELECT COUNT(*) FROM big", out, 1, &rows);
    if (rc != 0 || atol(out[0]) != g_rows) anomaly("round %d: big has %s rows, expected %ld", round, out[0], g_rows);
    rc = myq(&m, "SELECT COUNT(*), SUM(p) FROM side", out, 2, &rows);
    if (rc != 0 || atol(out[0]) != NSIDE) anomaly("round %d: side has %s rows (rc %d)", round, out[0], rc);
    char o2[2][64];
    if (myq(&m, "SELECT COUNT(*) FROM side WHERE p = 5", out, 1, &rows) == 0 && myq(&m, "SELECT COUNT(*) FROM side WHERE p + 0 = 5", o2, 1, &rows) == 0 &&
        strcmp(out[0], o2[0]))
        anomaly("round %d: side p = 5: %s by key, %s by scan", round, out[0], o2[0]);
    my_close(&m);
    return true;
}

static int dcmp(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static void sample(double t, int restarts) {
    long rss = rss_kb(), dkb = dir_kb(g_dir, 0);
    if (g_csv) fprintf(g_csv, "%.0f,%ld,%ld,%d,%ld", t, rss, dkb, restarts, atomic_load(&g_anomalies));
    fprintf(stderr, "[%5.0f s] rss %ld MB, files %ld MB, restarts %d, anomalies %ld |", t, rss / 1024, dkb / 1024, restarts, atomic_load(&g_anomalies));
    for (int k = 0; k < NK; k++) {
        Stat* s = &g_st[k];
        pthread_mutex_lock(&s->mx);
        double p50 = 0, p99 = 0;
        if (s->nlat) { qsort(s->lat, (size_t)s->nlat, sizeof(double), dcmp); p50 = s->lat[s->nlat / 2]; p99 = s->lat[(int)(s->nlat * 0.99)]; }
        if (g_csv) fprintf(g_csv, ",%ld,%ld,%ld,%.2f,%.2f", s->ops, s->errs, s->conflicts, p50, p99);
        if (s->ops || s->errs) fprintf(stderr, " %s %ld/%.1f/%.1f", KNAME[k], s->ops, p50, p99);
        s->ops = s->errs = s->conflicts = 0;
        s->nlat = 0;
        pthread_mutex_unlock(&s->mx);
    }
    if (g_csv) { fprintf(g_csv, "\n"); fflush(g_csv); }
    fprintf(stderr, "\n");
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s SERVER DATA_DIR [--minutes M] [--rows N] [--idle K] [--kill-min S] [--kill-max S] [--csv FILE] [--port P] [--http P] [--cache MB] [--seed X]\n", argv[0]); return 2; }
    g_server = argv[1];
    g_dir = argv[2];
    uint64_t seed = 12345;
    const char* csv = NULL;
    for (int i = 3; i + 1 < argc; i += 2) {
        const char* o = argv[i]; const char* v = argv[i + 1];
        if (!strcmp(o, "--minutes")) g_minutes = atof(v);
        else if (!strcmp(o, "--rows")) g_rows = atol(v);
        else if (!strcmp(o, "--idle")) g_idle = atoi(v);
        else if (!strcmp(o, "--kill-min")) g_kmin = atof(v);
        else if (!strcmp(o, "--kill-max")) g_kmax = atof(v);
        else if (!strcmp(o, "--csv")) csv = v;
        else if (!strcmp(o, "--port")) g_port = atoi(v);
        else if (!strcmp(o, "--http")) g_http = atoi(v);
        else if (!strcmp(o, "--cache")) g_cache = atoi(v);
        else if (!strcmp(o, "--seed")) seed = strtoull(v, NULL, 10);
        else if (!strcmp(o, "--read-kind")) g_read_kind = atoi(v);
        else if (!strcmp(o, "--mix")) sscanf(v, "%d,%d,%d,%d,%d", &g_mix[0], &g_mix[1], &g_mix[2], &g_mix[3], &g_mix[4]);
        else { fprintf(stderr, "unknown option %s\n", o); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    for (int k = 0; k < NK; k++) { pthread_mutex_init(&g_st[k].mx, NULL); g_st[k].caplat = 400000; g_st[k].lat = malloc(sizeof(double) * 400000); }
    if (csv) {
        g_csv = fopen(csv, "w");
        if (g_csv) {
            fprintf(g_csv, "t_s,rss_kb,files_kb,restarts,anomalies");
            for (int k = 0; k < NK; k++) fprintf(g_csv, ",%s_ops,%s_errs,%s_conflicts,%s_p50_ms,%s_p99_ms", KNAME[k], KNAME[k], KNAME[k], KNAME[k], KNAME[k]);
            fprintf(g_csv, "\n");
        }
    }
    mkdir(g_dir, 0755);
    double took = 0;
    if (!server_start(&took)) return 2;
    fprintf(stderr, "server up in %.0f ms; loading %ld rows...\n", took, g_rows);
    double t0 = now_ms();
    if (!setup()) { server_kill(); return 2; }
    fprintf(stderr, "loaded in %.0f s\n", (now_ms() - t0) / 1000);

    // lavoratori: 8 trasferimenti, 8 inserimenti (client 0..7), 12 letture, 1 scansione lunga, 1 DDL (+ le connessioni ferme)
    int kinds[MAXT];
    const int mixk[5] = { K_XFER, K_INS, K_READ, K_SCAN, K_DDL };
    g_nworkers = 0;
    for (int t = 0; t < 5; t++) for (int i = 0; i < g_mix[t] && g_nworkers < MAXT; i++) kinds[g_nworkers++] = mixk[t];
    pthread_t th[MAXT + 1];
    int cid = 0;
    for (int i = 0; i < g_nworkers; i++) {
        g_w[i].kind = kinds[i];
        g_w[i].id = kinds[i] == K_INS ? cid++ : 1000 + i;
        g_w[i].rng = seed * 7919 + (uint64_t)i * 104729 + 1;
        pthread_create(&th[i], NULL, worker_main, &g_w[i]);
    }
    g_ninserters = cid;
    pthread_t idle_th;
    pthread_create(&idle_th, NULL, idle_main, NULL);

    uint64_t rng = seed | 1;
    double start = now_ms(), end = start + g_minutes * 60000;
    double next_kill = start + (g_kmin + (double)(rnd_next(&rng) % 1000) / 1000.0 * (g_kmax - g_kmin)) * 1000;
    double next_sample = start + 10000;
    int restarts = 0;
    double max_recovery = 0, sum_recovery = 0;
    bool fatal = false;
    while (now_ms() < end && !fatal) {
        usleep(100000);
        double now = now_ms();
        if (now >= next_sample) { sample((now - start) / 1000, restarts); next_sample += 10000; }
        if (g_kmax > 0 && now >= next_kill) {
            server_kill();                                   // SIGKILL in mezzo al carico
            atomic_store(&g_pause, 1);
            park_dead();
            if (!server_start(&took)) { anomaly("restart %d: the server did not come back", restarts + 1); fatal = true; break; }
            restarts++;
            sum_recovery += took;
            if (took > max_recovery) max_recovery = took;
            verify(restarts);
            fprintf(stderr, "restart %d: back in %.0f ms, checks done, anomalies so far %ld\n", restarts, took, atomic_load(&g_anomalies));
            atomic_store(&g_pause, 0);
            next_kill = now_ms() + (g_kmin + (double)(rnd_next(&rng) % 1000) / 1000.0 * (g_kmax - g_kmin)) * 1000;
        }
    }
    // fine: un ultimo SIGKILL e un ultimo controllo, poi chiusura
    atomic_store(&g_pause, 1);
    if (!fatal) {
        if (!wait_parked(60000)) anomaly("the live server left %d clients without an answer for 60 s", g_nworkers + 1 - atomic_load(&g_parked));
        server_kill();
        park_dead();
        if (server_start(&took)) { restarts++; verify(restarts); sample((now_ms() - start) / 1000, restarts); server_kill(); }
        else anomaly("final restart failed");
    }
    atomic_store(&g_stop, 1);
    atomic_store(&g_pause, 0);
    for (int i = 0; i < g_nworkers; i++) pthread_join(th[i], NULL);
    pthread_join(idle_th, NULL);
    long ins = 0;
    for (int i = 0; i < g_nworkers; i++) if (g_w[i].kind == K_INS) ins += g_w[i].acked;
    fprintf(stderr, "done: %.1f min, %d SIGKILL restarts (recovery avg %.0f ms, max %.0f ms), %ld acknowledged inserts checked, anomalies %ld\n",
            (now_ms() - start) / 60000, restarts, restarts ? sum_recovery / restarts : 0, max_recovery, ins, atomic_load(&g_anomalies));
    if (g_csv) fclose(g_csv);
    return atomic_load(&g_anomalies) ? 1 : 0;
}
