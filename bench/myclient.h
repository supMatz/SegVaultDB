// Client MySQL minimo per i programmi di bench/ (protocollo 4.1, login come root senza password: i server dei bench
// sono aperti in locale). Una connessione per thread. Usato da wire.c (P3.14) e soak.c (P3.15).
#ifndef SV_BENCH_MYCLIENT_H
#define SV_BENCH_MYCLIENT_H
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
static inline void my_close(My* m) { if (m->fd >= 0) close(m->fd); m->fd = -1; }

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

// una query: la prima riga del primo risultato in out (ncols colonne, testo; NULL = "NULL"), *rows = righe; 0 = ok,
// codice d'errore MySQL (1213, 1205, ...) o -1 = connessione persa. Più statement separati da ';': conta l'ultimo
static inline int myq(My* m, const char* sql, char out[][64], int ncols, long* rows) {
    size_t sl = strlen(sql);
    uint8_t* q = malloc(sl + 1);
    if (!q) return -1;
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    bool sent = wr(m, q, sl + 1);
    free(q);
    if (!sent) return -1;
    if (rows) *rows = 0;
    int err = 0;
    for (bool more = true; more; ) {
        more = false;
        uint8_t* p;
        size_t n;
        if (!rd(m, &p, &n)) return -1;
        if (p[0] == 0) { size_t pos = 1; lenenc(p, &pos); lenenc(p, &pos); more = (p[pos] | p[pos + 1] << 8) & 8; free(p); continue; }
        if (p[0] == 0xff) { err = n >= 3 ? (p[1] | p[2] << 8) : 1; free(p); return err; }
        size_t pos = 0;
        int nc = (int)lenenc(p, &pos);
        free(p);
        for (int i = 0; i <= nc; i++) { if (!rd(m, &p, &n)) return -1; free(p); }
        long r = 0;
        for (;;) {
            if (!rd(m, &p, &n)) return -1;
            if (p[0] == 0xfe && n < 9) { more = (p[3] | p[4] << 8) & 8; free(p); break; }
            if (p[0] == 0xff) { err = n >= 3 ? (p[1] | p[2] << 8) : 1; free(p); return err; }
            if (r == 0 && out) {
                size_t ps = 0;
                for (int c = 0; c < nc && c < ncols && ps < n; c++) {
                    if (p[ps] == 0xfb) { snprintf(out[c], 64, "NULL"); ps++; continue; }
                    uint64_t l = lenenc(p, &ps);
                    size_t cl = l < 63 ? (size_t)l : 63;
                    memcpy(out[c], p + ps, cl);
                    out[c][cl] = 0;
                    ps += (size_t)l;
                }
            }
            r++;
            free(p);
        }
        if (rows) *rows = r;
    }
    return err;
}
#endif
