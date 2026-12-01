// P3.14: bench sul protocollo MySQL, lo stesso programma contro segvault-server e MariaDB (avviati da bench/wire.sh).
// Un client minimo (protocollo 4.1, login senza password: i server del bench sono aperti in locale), una connessione
// per thread. Per ogni scenario: operazioni al secondo e latenza p50 / p99 di una query.
//   ./bench_wire PORT NAME [secondi]   ->  righe "scenario  ops/s  p50_ms  p99_ms" su stdout, JSON con --json
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

typedef struct { int fd; uint8_t seq; } My;

static bool rd(My* m, uint8_t** out, size_t* n) {
    uint8_t h[4];
    size_t got = 0;
    while (got < 4) { ssize_t r = recv(m->fd, h + got, 4 - got, 0); if (r <= 0) return false; got += (size_t)r; }
    size_t len = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
    m->seq = (uint8_t)(h[3] + 1);
    uint8_t* b = malloc(len + 1);
    if (!b) return false;
    got = 0;
    while (got < len) { ssize_t r = recv(m->fd, b + got, len - got, 0); if (r <= 0) { free(b); return false; } got += (size_t)r; }
    b[len] = 0;
    *out = b;
    *n = len;
    return true;
}

static bool wr(My* m, const uint8_t* p, size_t n) {
    uint8_t h[4] = { (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), m->seq++ };
    return send(m->fd, h, 4, MSG_MORE) == 4 && send(m->fd, p, n, 0) == (ssize_t)n;
}

static bool connect_login(My* m, int port, const char* db) {
    m->fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (m->fd < 0 || connect(m->fd, (struct sockaddr*)&a, sizeof(a)) != 0) return false;
    int one = 1;
    setsockopt(m->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    uint8_t* p;
    size_t n;
    if (!rd(m, &p, &n)) return false;
    free(p);
    uint8_t lg[200];
    size_t k = 0;
    uint32_t caps = 0x200 | 0x8000 | 0x80000 | (db ? 8 : 0) | 0x10000 | 0x20000;
    lg[k++] = (uint8_t)caps; lg[k++] = (uint8_t)(caps >> 8); lg[k++] = (uint8_t)(caps >> 16); lg[k++] = (uint8_t)(caps >> 24);
    memset(lg + k, 0, 4); k += 4;
    lg[k++] = 45;
    memset(lg + k, 0, 23); k += 23;
    memcpy(lg + k, "root", 5); k += 5;
    lg[k++] = 0;                                         // nessuna password
    if (db) { memcpy(lg + k, db, strlen(db) + 1); k += strlen(db) + 1; }
    memcpy(lg + k, "mysql_native_password", 22); k += 22;
    if (!wr(m, lg, k) || !rd(m, &p, &n)) return false;
    if (p[0] == 0xfe) {                                  // cambio di plugin: risposta vuota (nessuna password)
        free(p);
        if (!wr(m, (const uint8_t*)"", 0) || !rd(m, &p, &n)) return false;
    }
    bool ok = p[0] == 0;
    if (!ok) fprintf(stderr, "login: %s\n", n > 9 ? (char*)p + 9 : "?");
    free(p);
    return ok;
}

static uint64_t lenenc(const uint8_t* p, size_t* pos) {
    uint8_t c = p[(*pos)++];
    if (c < 0xfb) return c;
    int k = c == 0xfc ? 2 : c == 0xfd ? 3 : 8;
    uint64_t v = 0;
    for (int i = 0; i < k; i++) v |= (uint64_t)p[*pos + i] << (8 * i);
    *pos += (size_t)k;
    return v;
}

// una query (o più, separate da ';'): righe ricevute, -1 = errore (messaggio su stderr una volta)
static long query(My* m, const char* sql) {
    size_t sl = strlen(sql);
    uint8_t* q = malloc(sl + 1);
    if (!q) return -1;
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    bool sent = wr(m, q, sl + 1);
    free(q);
    if (!sent) return -1;
    long rows = 0;
    for (bool more = true; more; ) {
        more = false;
        uint8_t* p;
        size_t n;
        if (!rd(m, &p, &n)) return -1;
        if (p[0] == 0) { size_t pos = 1; lenenc(p, &pos); lenenc(p, &pos); more = (p[pos] | p[pos + 1] << 8) & 8; free(p); continue; }
        if (p[0] == 0xff) {
            static atomic_int said;
            if (!atomic_exchange(&said, 1)) fprintf(stderr, "error: %s (%.80s)\n", n > 9 ? (char*)p + 9 : "?", sql);
            free(p);
            return -1;
        }
        size_t pos = 0;
        int ncols = (int)lenenc(p, &pos);
        free(p);
        for (int i = 0; i <= ncols; i++) { if (!rd(m, &p, &n)) return -1; free(p); }
        for (;;) {
            if (!rd(m, &p, &n)) return -1;
            if (p[0] == 0xfe && n < 9) { more = (p[3] | p[4] << 8) & 8; free(p); break; }
            rows++;
            free(p);
        }
    }
    return rows;
}

// ── scenari ──
static int g_port, g_rows = 100000;
static double g_secs = 3;
static bool g_json;
static const char* g_name;
static int g_run;                                        // scenario in corso: chiavi degli INSERT diverse tra scenari

typedef struct { int tid, kind; atomic_int* stop; long ops, errors; double* lat; int nlat, caplat; } W;

static void lat_add(W* w, double ms) {
    if (w->nlat == w->caplat) {
        int nc = w->caplat ? w->caplat * 2 : 4096;
        double* nv = realloc(w->lat, sizeof(double) * (size_t)nc);
        if (!nv) return;
        w->lat = nv;
        w->caplat = nc;
    }
    w->lat[w->nlat++] = ms;
}

enum { K_POINT, K_RANGE, K_INSERT, K_UPDATE_OWN, K_PAGE, K_IDX, K_COUNT };

static void* worker(void* a) {
    W* w = a;
    My m;
    if (!connect_login(&m, g_port, "wb")) { w->errors++; return NULL; }
    unsigned seed = 7u + (unsigned)w->tid * 7919u;
    char q[512];
    long k = 0;
    while (!atomic_load(w->stop)) {
        long r = 0;
        double t0 = now_ms();
        switch (w->kind) {
        case K_POINT:
            snprintf(q, sizeof(q), "SELECT nome, citta FROM s WHERE id = %u", rand_r(&seed) % (unsigned)g_rows);
            r = query(&m, q);
            break;
        case K_RANGE: {
            unsigned lo = rand_r(&seed) % (unsigned)(g_rows - 1000);
            snprintf(q, sizeof(q), "SELECT id, nome FROM s WHERE id BETWEEN %u AND %u", lo, lo + 999);
            r = query(&m, q);
            break;
        }
        case K_INSERT:
            snprintf(q, sizeof(q), "INSERT INTO ins VALUES (%lld, %ld, 'riga di prova')", (long long)g_run * 10000000000LL + (long long)w->tid * 100000000LL + k, k);
            r = query(&m, q);
            break;
        case K_UPDATE_OWN:                                   // righe diverse della stessa tabella, in autocommit
            snprintf(q, sizeof(q), "UPDATE s SET anno = anno + 1 WHERE id = %ld", (long)w->tid * 1000 + (k % 1000));
            r = query(&m, q);
            break;
        case K_IDX:                                          // indice secondario con molti duplicati, ORDER BY pk LIMIT
            snprintf(q, sizeof(q), "SELECT id, nome FROM s WHERE citta = 'citta%u' ORDER BY id LIMIT 5", rand_r(&seed) % 200);
            r = query(&m, q);
            break;
        case K_COUNT:                                        // scansione completa con filtro (colonna senza indice)
            r = query(&m, "SELECT COUNT(*) FROM s WHERE anno = 2001");
            break;
        case K_PAGE: {                                       // una pagina "WordPress": 12 query, letture per chiave e per indice
            unsigned p = rand_r(&seed) % (unsigned)g_rows;
            for (int i = 0; i < 10 && r >= 0; i++) {
                snprintf(q, sizeof(q), i % 3 == 0 ? "SELECT id, nome FROM s WHERE citta = 'citta%u' ORDER BY id LIMIT 5"
                                                  : "SELECT nome, anno FROM s WHERE id = %u", i % 3 == 0 ? (p + (unsigned)i) % 200 : (p + (unsigned)i * 31) % (unsigned)g_rows);
                r = query(&m, q);
            }
            if (r >= 0) r = query(&m, "SELECT COUNT(*) FROM s WHERE anno = 2001");
            if (r >= 0) { snprintf(q, sizeof(q), "UPDATE s SET anno = anno WHERE id = %u", p); r = query(&m, q); }
            break;
        }
        }
        double ms = now_ms() - t0;
        if (r < 0) w->errors++;
        else { w->ops++; lat_add(w, ms); }
        k++;
    }
    close(m.fd);
    return NULL;
}

static int dcmp(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }

static const char* g_only;                               // --only NOME: solo gli scenari che contengono NOME
static void run(const char* name, int kind, int nt, const char* unit) {
    if (g_only && !strstr(name, g_only)) return;
    atomic_int stop = 0;
    g_run++;
    W* w = calloc((size_t)nt, sizeof(W));
    pthread_t* th = calloc((size_t)nt, sizeof(pthread_t));
    for (int i = 0; i < nt; i++) { w[i] = (W){ i, kind, &stop, 0, 0, NULL, 0, 0 }; pthread_create(&th[i], NULL, worker, &w[i]); }
    usleep((useconds_t)(g_secs * 1e6));
    atomic_store(&stop, 1);
    long ops = 0, err = 0, nl = 0;
    for (int i = 0; i < nt; i++) { pthread_join(th[i], NULL); ops += w[i].ops; err += w[i].errors; nl += w[i].nlat; }
    double* all = malloc(sizeof(double) * (size_t)(nl ? nl : 1));
    long k = 0;
    for (int i = 0; i < nt; i++) { memcpy(all + k, w[i].lat, sizeof(double) * (size_t)w[i].nlat); k += w[i].nlat; free(w[i].lat); }
    qsort(all, (size_t)nl, sizeof(double), dcmp);
    double p50 = nl ? all[nl / 2] : 0, p99 = nl ? all[(long)(nl * 0.99)] : 0;
    double rate = ops / g_secs;
    if (kind == K_RANGE) rate *= 1000;                       // righe al secondo
    if (g_json) printf("{\"server\":\"%s\",\"name\":\"%s\",\"unit\":\"%s\",\"value\":%.1f,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"errors\":%ld}\n",
                       g_name, name, unit, rate, p50, p99, err);
    else printf("%-10s %-22s %12.1f %-10s p50 %8.3f ms  p99 %8.3f ms%s\n", g_name, name, rate, unit, p50, p99, err ? "  (errors!)" : "");
    fflush(stdout);
    free(all);
    free(w);
    free(th);
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s PORT NAME [seconds] [--json]\n", argv[0]); return 2; }
    g_port = atoi(argv[1]);
    g_name = argv[2];
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--json")) g_json = true; else if (!strcmp(argv[i], "--rows") && i + 1 < argc) g_rows = atoi(argv[++i]); else if (!strcmp(argv[i], "--only") && i + 1 < argc) g_only = argv[++i]; else g_secs = atof(argv[i]); }
    My m;
    if (!connect_login(&m, g_port, NULL)) { fprintf(stderr, "%s: cannot connect to port %d\n", g_name, g_port); return 1; }
    query(&m, "DROP DATABASE IF EXISTS wb");
    if (query(&m, "CREATE DATABASE wb") < 0 || query(&m, "USE wb") < 0) return 1;
    query(&m, "CREATE TABLE s (id INT PRIMARY KEY, nome VARCHAR(40), citta VARCHAR(20), anno INT, KEY s_citta (citta))");
    query(&m, "CREATE TABLE ins (id BIGINT PRIMARY KEY, k INT, t VARCHAR(40))");
    // caricamento: INSERT da 500 righe in una transazione (come un dump)
    static char buf[64000];
    double t0 = now_ms();
    query(&m, "BEGIN");
    for (int b = 0; b < g_rows; b += 500) {
        size_t l = (size_t)snprintf(buf, sizeof(buf), "INSERT INTO s VALUES ");
        for (int i = b; i < b + 500 && i < g_rows; i++)
            l += (size_t)snprintf(buf + l, sizeof(buf) - l, "%s(%d,'studente %d','citta%d',%d)", i > b ? "," : "", i, i, i % 200, 1990 + i % 30);
        if (query(&m, buf) < 0) return 1;
    }
    query(&m, "COMMIT");
    double tl = now_ms() - t0;
    if (g_json) printf("{\"server\":\"%s\",\"name\":\"bulk_load\",\"unit\":\"rows/s\",\"value\":%.1f}\n", g_name, g_rows / (tl / 1000));
    else printf("%-10s %-22s %12.1f rows/s\n", g_name, "bulk_load", g_rows / (tl / 1000));
    close(m.fd);
    run("point_1", K_POINT, 1, "queries/s");
    run("point_8", K_POINT, 8, "queries/s");
    run("point_32", K_POINT, 32, "queries/s");
    run("range_1000_8", K_RANGE, 8, "rows/s");
    run("insert_autocommit_1", K_INSERT, 1, "commits/s");
    run("insert_autocommit_8", K_INSERT, 8, "commits/s");
    run("update_rows_8", K_UPDATE_OWN, 8, "updates/s");
    run("index_order_limit_8", K_IDX, 8, "queries/s");
    run("count_scan_8", K_COUNT, 8, "queries/s");
    run("page_12q_8", K_PAGE, 8, "pages/s");
    return 0;
}
