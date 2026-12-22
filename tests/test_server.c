// Test del server HTTP/JSON: richieste reali su socket locali.
//   make test_server && ./test_server
#include "src/server/server.h"
#include "src/server/mysql_wire.h"
#include "src/server/json.h"
#include "src/bridge/db_api.h"
#include "src/bridge/auth.h"
#include "src/app/remote_db.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/stat.h>
#include <unistd.h>
#include <netinet/tcp.h>
#include <ctype.h>
#include "harness.h"



typedef struct { int status; char* body; JsonVal* json; } Resp;

static int connect_to(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return -1; }
    int one = 1;                     // intestazione e pacchetto in due send: senza, Nagle + ACK ritardato = 40 ms
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static long proc_kb(const char* key) {                  // VmRSS / VmHWM del processo in KB
    FILE* f = fopen("/proc/self/status", "r");
    char line[256];
    long v = -1;
    while (f && fgets(line, sizeof(line), f)) if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key));
    if (f) fclose(f);
    return v;
}

// ── client MySQL minimo (protocollo 4.1, mysql_native_password) ──
typedef struct { int fd; uint8_t seq; uint8_t scr[20]; } My;

static bool my_rd(My* m, uint8_t** out, size_t* n) {
    uint8_t h[4];
    size_t got = 0;
    while (got < 4) { ssize_t r = recv(m->fd, h + got, 4 - got, 0); if (r <= 0) return false; got += (size_t)r; }
    size_t len = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
    m->seq = (uint8_t)(h[3] + 1);
    uint8_t* b = malloc(len + 1);
    got = 0;
    while (got < len) { ssize_t r = recv(m->fd, b + got, len - got, 0); if (r <= 0) { free(b); return false; } got += (size_t)r; }
    b[len] = 0;
    *out = b; *n = len;
    return true;
}

static bool my_wr(My* m, const uint8_t* p, size_t n) {
    uint8_t h[4] = { (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), m->seq++ };
    return send(m->fd, h, 4, 0) == 4 && send(m->fd, p, n, 0) == (ssize_t)n;
}

// risposta al nonce per il plugin: mysql_native_password (20 byte) o caching_sha2_password (32 byte)
static size_t my_scramble(const char* plugin, const char* pw, const uint8_t nonce[20], uint8_t out[32]) {
    if (!pw[0]) return 0;
    if (!strcmp(plugin, "caching_sha2_password")) {
        uint8_t s1[32], s2[32], buf[52], x[32];
        auth_sha256(pw, strlen(pw), s1);
        auth_sha256(s1, 32, s2);
        memcpy(buf, s2, 32); memcpy(buf + 32, nonce, 20);
        auth_sha256(buf, 52, x);
        for (int i = 0; i < 32; i++) out[i] = s1[i] ^ x[i];
        return 32;
    }
    uint8_t a[20], b[20], buf[40], x[20];
    auth_sha1(pw, strlen(pw), a);
    auth_sha1(a, 20, b);
    memcpy(buf, nonce, 20); memcpy(buf + 20, b, 20);
    auth_sha1(buf, 40, x);
    for (int i = 0; i < 20; i++) out[i] = a[i] ^ x[i];
    return 20;
}

static const char* g_my_plugin = "mysql_native_password";   // plugin della prima risposta
static bool g_my_local_files;                                // il login chiede CLIENT_LOCAL_FILES (LOAD DATA LOCAL INFILE)
static bool g_my_full_auth;                                  // l'ultimo login ha chiesto la password in chiaro?
static int  g_my_switches;                                   // cambi di plugin chiesti dal server nell'ultimo login

// dopo la risposta al login: cambio di plugin (0xfe), accesso veloce (0x01 0x03), accesso completo (0x01 0x04:
// password in chiaro, solo se secure); true con l'OK finale
static bool my_finish_login(My* m, const char* pw, bool secure, char* err, size_t en) {
    uint8_t* p; size_t n;
    g_my_full_auth = false;
    g_my_switches = 0;
    if (!my_rd(m, &p, &n)) { snprintf(err, en, "no reply to login"); return false; }
    for (int step = 0; step < 4; step++) {
        if (p[0] == 0xfe && n > 1) {                         // AuthSwitchRequest
            g_my_switches++;
            char plugin[64];
            snprintf(plugin, sizeof(plugin), "%s", (char*)p + 1);
            size_t pl = strlen(plugin) + 2;
            uint8_t nonce[20] = {0};
            if (n >= pl + 20) memcpy(nonce, p + pl, 20);
            memcpy(m->scr, nonce, 20);
            free(p);
            uint8_t r[32];
            size_t rl = my_scramble(plugin, pw, nonce, r);
            if (!my_wr(m, r, rl) || !my_rd(m, &p, &n)) { snprintf(err, en, "no reply after auth switch"); return false; }
            continue;
        }
        if (p[0] == 0x01 && n == 2 && p[1] == 0x03 && !g_my_full_auth) {   // accesso veloce riuscito: segue l'OK
            free(p);
            if (!my_rd(m, &p, &n)) { snprintf(err, en, "no OK after fast auth"); return false; }
            continue;
        }
        if (p[0] == 0x01 && n == 2 && p[1] == 0x04) {        // serve la password in chiaro
            free(p);
            g_my_full_auth = true;
            if (!secure) { snprintf(err, en, "full authentication needs a secure channel"); return false; }
            if (!my_wr(m, (const uint8_t*)pw, strlen(pw) + 1) || !my_rd(m, &p, &n)) { snprintf(err, en, "no reply to full auth"); return false; }
            continue;
        }
        break;
    }
    bool ok = p[0] == 0;
    if (!ok && p[0] == 0xff && n > 9) snprintf(err, en, "%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9);
    free(p);
    return ok;
}

// login su un socket già connesso
static bool my_login_fd(My* m, const char* user, const char* pw, const char* db, bool secure, char* err, size_t en) {
    err[0] = '\0';
    uint8_t* p; size_t n;
    if (m->fd < 0 || !my_rd(m, &p, &n)) { snprintf(err, en, "no handshake"); return false; }
    uint8_t scr[20];
    size_t pos = 1 + strlen((char*)p + 1) + 1 + 4;      // protocollo, versione, id
    memcpy(scr, p + pos, 8);
    pos += 8 + 1 + 2 + 1 + 2 + 2 + 1 + 10;
    memcpy(scr + 8, p + pos, 12);
    memcpy(m->scr, scr, 20);
    free(p);
    uint8_t tokn[32];
    size_t tl = my_scramble(g_my_plugin, pw, scr, tokn);
    uint8_t lg[300];
    size_t k = 0;
    uint32_t caps = 0x200 | 0x8000 | 0x80000 | (db ? 8 : 0) | 0x10000 | 0x20000 | (g_my_local_files ? 0x80 : 0);
    lg[k++] = (uint8_t)caps; lg[k++] = (uint8_t)(caps >> 8); lg[k++] = (uint8_t)(caps >> 16); lg[k++] = (uint8_t)(caps >> 24);
    memset(lg + k, 0, 4); k += 4;
    lg[k++] = 45;
    memset(lg + k, 0, 23); k += 23;
    memcpy(lg + k, user, strlen(user) + 1); k += strlen(user) + 1;
    lg[k++] = (uint8_t)tl; memcpy(lg + k, tokn, tl); k += tl;
    if (db) { memcpy(lg + k, db, strlen(db) + 1); k += strlen(db) + 1; }
    memcpy(lg + k, g_my_plugin, strlen(g_my_plugin) + 1); k += strlen(g_my_plugin) + 1;
    if (!my_wr(m, lg, k)) { snprintf(err, en, "no reply to login"); return false; }
    return my_finish_login(m, pw, secure, err, en);
}

// connessione e login; NULL + messaggio in err se rifiutata
static bool my_connect(My* m, int port, const char* user, const char* pw, const char* db, char* err, size_t en) {
    m->fd = connect_to(port);
    return my_login_fd(m, user, pw, db, false, err, en);
}

// COM_CHANGE_USER: "OK" o "ERR:codice"
static void my_change_user(My* m, const char* user, const char* pw, const char* db, char* out, size_t on) {
    uint8_t a[20], b[20], buf[40], x[20], tokn[20];
    auth_sha1(pw, strlen(pw), a);
    auth_sha1(a, 20, b);
    memcpy(buf, m->scr, 20); memcpy(buf + 20, b, 20);
    auth_sha1(buf, 40, x);
    for (int i = 0; i < 20; i++) tokn[i] = a[i] ^ x[i];
    uint8_t q[300];
    size_t k = 0;
    q[k++] = 0x11;
    memcpy(q + k, user, strlen(user) + 1); k += strlen(user) + 1;
    q[k++] = 20; memcpy(q + k, tokn, 20); k += 20;
    memcpy(q + k, db, strlen(db) + 1); k += strlen(db) + 1;
    q[k++] = 45; q[k++] = 0;
    memcpy(q + k, "mysql_native_password", 22); k += 22;
    m->seq = 0;
    char e[300];
    if (!my_wr(m, q, k)) { snprintf(out, on, "io"); return; }
    if (my_finish_login(m, pw, false, e, sizeof(e))) snprintf(out, on, "OK");
    else snprintf(out, on, "ERR:%u", (unsigned)atoi(e));
}

static uint64_t my_lenenc(const uint8_t* p, size_t* pos) {
    uint8_t c = p[(*pos)++];
    if (c < 0xfb) return c;
    int k = c == 0xfc ? 2 : c == 0xfd ? 3 : 8;
    uint64_t v = 0;
    for (int i = 0; i < k; i++) v |= (uint64_t)p[*pos + i] << (8 * i);
    *pos += (size_t)k;
    return v;
}

static _Thread_local unsigned g_my_warn;                 // avvisi dell'ultimo OK di my_query (per thread)

// nomi delle colonne di un risultato come li manda il protocollo: "tabella.nome|..." (tabella vuota: ".nome")
static void my_colnames(My* m, const char* sql, char* out, size_t on) {
    out[0] = '\0';
    uint8_t q[1024];
    size_t sl = strlen(sql);
    if (sl + 1 > sizeof(q)) return;
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    if (!my_wr(m, q, sl + 1)) return;
    uint8_t* p; size_t n;
    if (!my_rd(m, &p, &n)) return;
    if (p[0] == 0 || p[0] == 0xff) { snprintf(out, on, "%s", p[0] ? "ERR" : "OK"); free(p); return; }
    size_t pos = 0, ol = 0;
    int ncols = (int)my_lenenc(p, &pos);
    free(p);
    for (int i = 0; i < ncols; i++) {
        if (!my_rd(m, &p, &n)) return;
        pos = 0;
        char f[6][128];
        for (int k = 0; k < 6; k++) {                      // catalog, schema, table, org_table, name, org_name
            uint64_t l = my_lenenc(p, &pos);
            snprintf(f[k], sizeof(f[k]), "%.*s", (int)(l < 127 ? l : 127), (char*)p + pos);
            pos += (size_t)l;
        }
        ol += (size_t)snprintf(out + ol, on - ol, "%s%s.%s", i ? "|" : "", f[2], f[4]);
        free(p);
    }
    if (!my_rd(m, &p, &n)) return;                         // EOF dopo le colonne
    free(p);
    for (;;) {                                             // righe fino all'EOF finale
        if (!my_rd(m, &p, &n)) return;
        bool end = p[0] == 0xfe && n < 9;
        free(p);
        if (end) break;
    }
}

// esegue una query: "OK:n" / "ERR:codice messaggio" / righe "a|b;c|d" (più risultati separati da " / ")
static void my_query(My* m, const char* sql, char* out, size_t on) {
    out[0] = '\0';
    size_t ol = 0;
    uint8_t qb[4096];
    size_t sl = strlen(sql);
    uint8_t* q = sl + 1 <= sizeof(qb) ? qb : malloc(sl + 1);   // (prima 4 KB fissi: una query più lunga traboccava)
    if (!q) { snprintf(out, on, "out of memory"); return; }
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    bool sent = my_wr(m, q, sl + 1);
    if (q != qb) free(q);
    if (!sent) { snprintf(out, on, "send failed"); return; }
    for (bool more = true; more; ) {
        more = false;
        uint8_t* p; size_t n;
        if (!my_rd(m, &p, &n)) { snprintf(out + ol, on - ol, "read failed"); return; }
        if (ol) ol += (size_t)snprintf(out + ol, on - ol, " / ");
        if (p[0] == 0) {
            size_t pos = 1;
            uint64_t aff = my_lenenc(p, &pos);
            my_lenenc(p, &pos);
            unsigned st = p[pos] | p[pos + 1] << 8;
            g_my_warn = p[pos + 2] | p[pos + 3] << 8;
            more = (st & 8) != 0;
            ol += (size_t)snprintf(out + ol, on - ol, "OK:%llu", (unsigned long long)aff);
            free(p);
            continue;
        }
        if (p[0] == 0xff) { ol += (size_t)snprintf(out + ol, on - ol, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9); free(p); return; }
        size_t pos = 0;
        int ncols = (int)my_lenenc(p, &pos);
        free(p);
        for (int i = 0; i <= ncols; i++) { if (!my_rd(m, &p, &n)) return; free(p); }   // colonne + EOF
        bool first = true;
        for (;;) {
            if (!my_rd(m, &p, &n)) return;
            if (p[0] == 0xfe && n < 9) { unsigned st = p[3] | p[4] << 8; more = (st & 8) != 0; free(p); break; }
            if (!first) ol += (size_t)snprintf(out + ol, on - ol, ";");
            first = false;
            pos = 0;
            for (int c = 0; c < ncols; c++) {
                if (c) ol += (size_t)snprintf(out + ol, on - ol, "|");
                if (p[pos] == 0xfb) { pos++; ol += (size_t)snprintf(out + ol, on - ol, "NULL"); continue; }
                uint64_t l = my_lenenc(p, &pos);
                ol += (size_t)snprintf(out + ol, on - ol, "%.*s", (int)l, (char*)p + pos);
                pos += (size_t)l;
            }
            free(p);
        }
    }
}

// LOAD DATA LOCAL INFILE: il server chiede il file (0xFB + nome), il client manda i byte a pezzi e un pacchetto vuoto
static void my_query_local(My* m, const char* sql, const char* want, const char* data, size_t len, char* out, size_t on) {
    out[0] = '\0';
    size_t sl = strlen(sql);
    uint8_t* q = malloc(sl + 1);
    if (!q) { snprintf(out, on, "out of memory"); return; }
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    bool sent = my_wr(m, q, sl + 1);
    free(q);
    if (!sent) { snprintf(out, on, "send failed"); return; }
    uint8_t* p; size_t n;
    if (!my_rd(m, &p, &n)) { snprintf(out, on, "read failed"); return; }
    if (p[0] != 0xfb) {                                     // di solito un errore (per esempio 1148 senza il flag)
        if (p[0] == 0xff && n > 9) snprintf(out, on, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9);
        else if (p[0] == 0) snprintf(out, on, "OK");
        else snprintf(out, on, "unexpected packet");
        free(p);
        return;
    }
    char got[512];
    snprintf(got, sizeof(got), "%.*s", (int)(n > 511 ? 511 : n - 1), (char*)p + 1);
    free(p);
    if (strcmp(got, want)) { snprintf(out, on, "FILE:%s", got); return; }
    size_t half = len > 1 ? len / 2 : len;                  // due pacchetti (o uno), poi quello vuoto
    bool ok = my_wr(m, (const uint8_t*)data, half);
    if (ok && len > half) ok = my_wr(m, (const uint8_t*)data + half, len - half);
    if (ok) ok = my_wr(m, (const uint8_t*)"", 0);
    if (!ok) { snprintf(out, on, "send data failed"); return; }
    if (!my_rd(m, &p, &n)) { snprintf(out, on, "read failed"); return; }
    if (p[0] == 0) {
        size_t pos = 1;
        uint64_t aff = my_lenenc(p, &pos);
        snprintf(out, on, "OK:%llu", (unsigned long long)aff);
    } else if (p[0] == 0xff && n > 9) {
        snprintf(out, on, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9);
    } else snprintf(out, on, "unexpected response");
    free(p);
}

// SELECT -> flag delle definizioni di colonna (P2.8), restituisce il numero di colonne (-1 = errore)
static int my_col_flags(My* m, const char* sql, unsigned* flags, int maxc) {
    uint8_t q[4096];
    q[0] = 3;
    size_t sl = strlen(sql);
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    uint8_t* p; size_t n;
    if (!my_wr(m, q, sl + 1) || !my_rd(m, &p, &n)) return -1;
    if (p[0] == 0xff || p[0] == 0) { free(p); return -1; }
    size_t pos = 0;
    int ncols = (int)my_lenenc(p, &pos);
    free(p);
    for (int i = 0; i < ncols; i++) {
        if (!my_rd(m, &p, &n)) return -1;
        pos = 0;
        for (int k = 0; k < 6; k++) { uint64_t l = my_lenenc(p, &pos); pos += (size_t)l; }
        pos += 1 + 2 + 4 + 1;                                  // 0x0c, charset, lunghezza, tipo
        if (i < maxc) flags[i] = p[pos] | p[pos + 1] << 8;
        free(p);
    }
    for (int eofs = 0; eofs < 2; ) {                           // EOF, righe, EOF
        if (!my_rd(m, &p, &n)) return -1;
        if (p[0] == 0xfe && n < 9) eofs++;
        free(p);
    }
    return ncols;
}

// prepared statement: PREPARE -> id (0 = errore, messaggio in out), numero di parametri e colonne
static uint32_t my_prepare(My* m, const char* sql, int* np, int* nc, char* out, size_t on) {
    uint8_t q[4096];
    q[0] = 0x16;
    size_t sl = strlen(sql);
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    out[0] = '\0';
    uint8_t* p; size_t n;
    if (!my_wr(m, q, sl + 1) || !my_rd(m, &p, &n)) { snprintf(out, on, "io"); return 0; }
    if (p[0] == 0xff) { snprintf(out, on, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9); free(p); return 0; }
    uint32_t id = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    *nc = p[5] | p[6] << 8;
    *np = p[7] | p[8] << 8;
    free(p);
    int skip = (*np ? *np + 1 : 0) + (*nc ? *nc + 1 : 0);   // definizioni + EOF
    for (int i = 0; i < skip; i++) { if (!my_rd(m, &p, &n)) return 0; free(p); }
    return id;
}

// EXECUTE con un solo parametro di byte arbitrari (anche 0x00): solo l'esito OK / ERR
static void my_execute_bytes(My* m, uint32_t id, const uint8_t* v, size_t vl, char* out, size_t on) {
    uint8_t q[1024];
    size_t k = 0;
    q[k++] = 0x17;
    for (int i = 0; i < 4; i++) q[k++] = (uint8_t)(id >> (8 * i));
    q[k++] = 0;
    q[k++] = 1; q[k++] = 0; q[k++] = 0; q[k++] = 0;
    q[k++] = 0;                                            // bitmap dei NULL
    q[k++] = 1;
    q[k++] = 0xfc; q[k++] = 0;                             // tipo BLOB
    q[k++] = 0xfc; q[k++] = (uint8_t)vl; q[k++] = (uint8_t)(vl >> 8);
    memcpy(q + k, v, vl);
    k += vl;
    m->seq = 0;
    uint8_t* p; size_t n;
    if (!my_wr(m, q, k) || !my_rd(m, &p, &n)) { snprintf(out, on, "io"); return; }
    if (p[0] == 0) snprintf(out, on, "OK");
    else snprintf(out, on, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9);
    free(p);
}

// EXECUTE senza parametri con CURSOR_TYPE_READ_ONLY: colonne ed EOF; restituisce lo stato dell'EOF (-1 = errore)
static int my_execute_cursor(My* m, uint32_t id) {
    uint8_t q[16];
    size_t k = 0;
    q[k++] = 0x17;
    for (int i = 0; i < 4; i++) q[k++] = (uint8_t)(id >> (8 * i));
    q[k++] = 1;                                            // CURSOR_TYPE_READ_ONLY
    q[k++] = 1; q[k++] = 0; q[k++] = 0; q[k++] = 0;
    m->seq = 0;
    uint8_t* p; size_t n;
    if (!my_wr(m, q, k) || !my_rd(m, &p, &n)) return -1;
    if (p[0] == 0xff || p[0] == 0) { free(p); return -1; }
    size_t pos = 0;
    int ncols = (int)my_lenenc(p, &pos);
    free(p);
    for (int i = 0; i < ncols; i++) { if (!my_rd(m, &p, &n)) return -1; free(p); }
    if (!my_rd(m, &p, &n)) return -1;
    int st = p[0] == 0xfe ? (p[3] | p[4] << 8) : -1;
    free(p);
    return st;
}

// COM_STMT_FETCH: quante righe arrivano, lo stato dell'EOF in *st (out: "ERR:..." se errore)
static int my_fetch(My* m, uint32_t id, uint32_t rows, int* st, char* out, size_t on) {
    uint8_t q[9] = { 0x1c };
    for (int i = 0; i < 4; i++) { q[1 + i] = (uint8_t)(id >> (8 * i)); q[5 + i] = (uint8_t)(rows >> (8 * i)); }
    m->seq = 0;
    out[0] = 0;
    *st = -1;
    if (!my_wr(m, q, 9)) return -1;
    int got = 0;
    for (;;) {
        uint8_t* p; size_t n;
        if (!my_rd(m, &p, &n)) return -1;
        if (p[0] == 0xff) { snprintf(out, on, "ERR:%u", (unsigned)(p[1] | p[2] << 8)); free(p); return -1; }
        if (p[0] == 0xfe && n < 9) { *st = p[3] | p[4] << 8; free(p); return got; }
        got++;
        free(p);
    }
}

// EXECUTE con parametri di testo (NULL = valore NULL) o un intero (vals[i] che inizia con '#');
// risultato come my_query, le colonne di tipo BIGINT lette in binario
static uint8_t g_my_types[32];                            // tipi delle colonne dell'ultimo my_execute (P3.13)
static bool g_my_unsigned[32];                            // e il flag UNSIGNED (32)
static void my_execute(My* m, uint32_t id, int np, const char* const* vals, char* out, size_t on) {
    uint8_t q[4096];
    size_t k = 0;
    q[k++] = 0x17;
    for (int i = 0; i < 4; i++) q[k++] = (uint8_t)(id >> (8 * i));
    q[k++] = 0;
    q[k++] = 1; q[k++] = 0; q[k++] = 0; q[k++] = 0;
    if (np) {
        size_t nb = ((size_t)np + 7) / 8;
        memset(q + k, 0, nb);
        for (int i = 0; i < np; i++) if (!vals[i]) q[k + (size_t)i / 8] |= (uint8_t)(1u << (i % 8));
        k += nb;
        q[k++] = 1;
        for (int i = 0; i < np; i++) { q[k++] = vals[i] && vals[i][0] == '#' ? 8 : 0xfd; q[k++] = 0; }
        for (int i = 0; i < np; i++) {
            if (!vals[i]) continue;
            if (vals[i][0] == '#') { long long v = atoll(vals[i] + 1); for (int b = 0; b < 8; b++) q[k++] = (uint8_t)((unsigned long long)v >> (8 * b)); }
            else { size_t l = strlen(vals[i]); q[k++] = (uint8_t)l; memcpy(q + k, vals[i], l); k += l; }
        }
    }
    m->seq = 0;
    out[0] = '\0';
    uint8_t* p; size_t n;
    if (!my_wr(m, q, k) || !my_rd(m, &p, &n)) { snprintf(out, on, "io"); return; }
    if (p[0] == 0) { size_t pos = 1; snprintf(out, on, "OK:%llu", (unsigned long long)my_lenenc(p, &pos)); free(p); return; }
    if (p[0] == 0xff) { snprintf(out, on, "ERR:%u %s", (unsigned)(p[1] | p[2] << 8), (char*)p + 9); free(p); return; }
    size_t pos = 0;
    int ncols = (int)my_lenenc(p, &pos);
    free(p);
    uint8_t types[32];
    for (int i = 0; i < ncols; i++) {                      // tipo: dopo catalogo, schema, tabelle, nomi, 0x0c, charset, len
        if (!my_rd(m, &p, &n)) return;
        pos = 0;
        for (int f = 0; f < 6; f++) { uint64_t l = my_lenenc(p, &pos); pos += (size_t)l; }
        types[i < 32 ? i : 31] = p[pos + 1 + 2 + 4];
        g_my_types[i < 32 ? i : 31] = types[i < 32 ? i : 31];
        g_my_unsigned[i < 32 ? i : 31] = (p[pos + 1 + 2 + 4 + 1] & 32) != 0;
        free(p);
    }
    if (!my_rd(m, &p, &n)) return;
    free(p);
    size_t ol = 0;
    for (bool first = true;; first = false) {
        if (!my_rd(m, &p, &n)) return;
        if (p[0] == 0xfe && n < 9) { free(p); break; }
        if (!first) ol += (size_t)snprintf(out + ol, on - ol, ";");
        size_t nb = ((size_t)ncols + 9) / 8;
        pos = 1 + nb;
        for (int c = 0; c < ncols; c++) {
            if (c) ol += (size_t)snprintf(out + ol, on - ol, "|");
            if (p[1 + (c + 2) / 8] & (1u << ((c + 2) % 8))) { ol += (size_t)snprintf(out + ol, on - ol, "NULL"); continue; }
            if (types[c] == 8) {
                unsigned long long u = 0;
                for (int b = 0; b < 8; b++) u |= (unsigned long long)p[pos + b] << (8 * b);
                long long v = (long long)u;
                pos += 8;
                ol += (size_t)snprintf(out + ol, on - ol, "%lld", v);
            } else if (types[c] == 5) {
                double d; memcpy(&d, p + pos, 8); pos += 8;
                ol += (size_t)snprintf(out + ol, on - ol, "%g", d);
            } else if (types[c] == 1) {                    // TINY, SHORT, INT24 (in 4 byte): col segno
                int v = g_my_unsigned[c < 32 ? c : 31] ? (int)p[pos] : (int)(int8_t)p[pos];
                pos++;
                ol += (size_t)snprintf(out + ol, on - ol, "%d", v);
            } else if (types[c] == 2) {
                ol += (size_t)snprintf(out + ol, on - ol, "%d", (int)(int16_t)(p[pos] | p[pos + 1] << 8));
                pos += 2;
            } else if (types[c] == 9) {
                ol += (size_t)snprintf(out + ol, on - ol, "%d", (int)(int32_t)((uint32_t)p[pos] | (uint32_t)p[pos + 1] << 8 | (uint32_t)p[pos + 2] << 16 | (uint32_t)p[pos + 3] << 24));
                pos += 4;
            } else {
                uint64_t l = my_lenenc(p, &pos);
                ol += (size_t)snprintf(out + ol, on - ol, "%.*s", (int)l, (char*)p + pos);
                pos += (size_t)l;
            }
        }
        free(p);
    }
}

static void send_str(int fd, const char* s, size_t n) {
    while (n > 0) { ssize_t w = send(fd, s, n, MSG_NOSIGNAL); if (w <= 0) return; s += w; n -= (size_t)w; }
}

// legge una risposta (Content-Length) dal socket; buf/len conservano i byte in eccesso
static Resp read_resp(int fd, char** buf, size_t* len, size_t* cap) {
    Resp r = { 0, NULL, NULL };
    for (;;) {
        char* he = *buf ? strstr(*buf, "\r\n\r\n") : NULL;
        if (he) {
            size_t hl = (size_t)(he - *buf) + 4;
            sscanf(*buf, "HTTP/1.1 %d", &r.status);
            char* cl = strcasestr(*buf, "Content-Length:");
            size_t blen = cl && cl < he ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
            while (*len < hl + blen) {
                if (*cap < hl + blen + 1) { *cap = hl + blen + 1; *buf = realloc(*buf, *cap); }
                ssize_t g = recv(fd, *buf + *len, *cap - 1 - *len, 0);
                if (g <= 0) return r;
                *len += (size_t)g;
                (*buf)[*len] = '\0';
            }
            r.body = malloc(blen + 1);
            memcpy(r.body, *buf + hl, blen);
            r.body[blen] = '\0';
            char err[128];
            r.json = blen ? json_parse(r.body, blen, err, sizeof(err)) : NULL;
            memmove(*buf, *buf + hl + blen, *len - hl - blen);
            *len -= hl + blen;
            (*buf)[*len] = '\0';
            return r;
        }
        if (*cap < *len + 4097) { *cap = *len + 8192; *buf = realloc(*buf, *cap); }
        ssize_t g = recv(fd, *buf + *len, *cap - 1 - *len, 0);
        if (g <= 0) return r;
        *len += (size_t)g;
        (*buf)[*len] = '\0';
    }
}

static void resp_free(Resp* r) { free(r->body); json_free(r->json); }

// richiesta su una connessione nuova
static Resp request(int port, const char* method, const char* path, const char* headers, const char* body) {
    int fd = connect_to(port);
    Resp r = { 0, NULL, NULL };
    if (fd < 0) return r;
    char head[4096];
    size_t bl = body ? strlen(body) : 0;
    int n = snprintf(head, sizeof(head), "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n%s%s", method, path, headers ? headers : "",
                     body ? "" : "\r\n");
    if (body) n += snprintf(head + n, sizeof(head) - (size_t)n, "Content-Length: %zu\r\n\r\n", bl);
    send_str(fd, head, (size_t)n);
    if (body) send_str(fd, body, bl);
    char* buf = NULL; size_t len = 0, cap = 0;
    r = read_resp(fd, &buf, &len, &cap);
    free(buf);
    close(fd);
    return r;
}

static Resp query(int port, const char* json_body) {
    return request(port, "POST", "/api/v1/query", "Content-Type: application/json\r\n", json_body);
}

static bool resp_ok(const Resp* r) {
    const JsonVal* ok = json_get(r->json, "ok");
    return ok && ok->type == JSON_BOOL && ok->boolean;
}

// results[i].rows[row][col] (righe come array)
static const JsonVal* cell_at(const Resp* r, int res, int row, int col) {
    const JsonVal* rs = json_get(r->json, "results");
    if (!rs || rs->type != JSON_ARRAY || res >= rs->count) return NULL;
    const JsonVal* rows = json_get(&rs->items[res], "rows");
    if (!rows || row >= rows->count) return NULL;
    const JsonVal* rw = &rows->items[row];
    if (rw->type == JSON_ARRAY) return col < rw->count ? &rw->items[col] : NULL;
    return col < rw->count ? &rw->items[col] : NULL;
}

static const char* err_msg(const Resp* r) {
    const JsonVal* e = json_get(json_get(r->json, "error"), "message");
    return e && e->type == JSON_STRING ? e->str : "";
}

static void* run_server(void* s) { sv_server_run((SvServer*)s); return NULL; }

// "Authorization: Basic ..." per user:pass
static void basic_hdr(char* out, size_t n, const char* user, const char* pass) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char in[200], b64[200];
    int l = snprintf(in, sizeof(in), "%s:%s", user, pass), k = 0;
    for (int i = 0; i < l; i += 3) {
        unsigned v = (unsigned char)in[i] << 16 | (i + 1 < l ? (unsigned char)in[i + 1] << 8 : 0) | (i + 2 < l ? (unsigned char)in[i + 2] : 0);
        b64[k++] = T[v >> 18 & 63]; b64[k++] = T[v >> 12 & 63];
        b64[k++] = i + 1 < l ? T[v >> 6 & 63] : '=';
        b64[k++] = i + 2 < l ? T[v & 63] : '=';
    }
    b64[k] = '\0';
    snprintf(out, n, "Content-Type: application/json\r\nAuthorization: Basic %s\r\n", b64);
}

typedef struct { int port; int i; } FakeLogin;
static void* fake_login(void* a) {                   // un login sbagliato con un nome sempre diverso
    FakeLogin* f = a;
    char u[32], h[300];
    snprintf(u, sizeof(u), "fake%d", f->i);
    basic_hdr(h, sizeof(h), u, "x");
    Resp r = request(f->port, "POST", "/api/v1/query", h, "{\"sql\":\"SELECT 1\"}");
    resp_free(&r);
    return NULL;
}

// ── concorrenza: più client che scrivono insieme ──
static int g_port;
static volatile int g_waiter_done, g_waiter_count = -1;
// richiesta senza sessione mentre un'altra sessione ha una transazione aperta
static void* count_after_commit(void* arg) {
    (void)arg;
    Resp r = request(g_port, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n",
                     "{\"sql\":\"SELECT COUNT(*) FROM conc WHERE id = 900001\"}");
    const JsonVal* c = cell_at(&r, 0, 0, 0);
    g_waiter_count = c ? (int)c->number : -2;
    resp_free(&r);
    g_waiter_done = 1;
    return NULL;
}
static void* writer(void* arg) {
    int id = (int)(long)arg;
    for (int i = 0; i < 25; i++) {
        char b[256];
        snprintf(b, sizeof(b), "{\"database\":\"t\",\"sql\":\"INSERT INTO conc VALUES (?, ?)\",\"params\":[%d,%d]}", id * 1000 + i, id);
        Resp r = query(g_port, b);
        if (!resp_ok(&r)) { g_fail++; printf("FAIL concurrent insert: %s\n", r.body ? r.body : "(no response)"); }
        resp_free(&r);
    }
    return NULL;
}

// uno statement su una connessione MySQL in un thread (transazioni concorrenti)
typedef struct { My* m; const char* sql; char out[512]; } CcArg;
static void* cc_thread(void* p) { CcArg* a = p; char o[512]; my_query(a->m, a->sql, o, sizeof(o)); snprintf(a->out, sizeof(a->out), "%s", o); return NULL; }

// P3.15: scansioni lunghe in un thread finché stop (lettori accanto agli scrittori)
typedef struct { My* m; atomic_int* stop; int n; } LrArg;
static void* lr_thread(void* p) {
    LrArg* a = p;
    char o[512];
    while (!atomic_load(a->stop)) { my_query(a->m, "SELECT COUNT(*), MAX(pad) FROM lrbig WHERE pad <> 'x'", o, sizeof(o)); a->n++; }
    return NULL;
}

// P1.20: 60 INSERT in autocommit sulla tabella gw<t> di una connessione; ok = quanti riusciti
typedef struct { My* m; int t; int ok; } GwArg;
static void* gw_thread(void* p) {
    GwArg* a = p;
    for (int k = 0; k < 60; k++) {
        char q[96], o[256];
        snprintf(q, sizeof(q), "INSERT INTO gw%d VALUES (%d, %d)", a->t, k, k);
        my_query(a->m, q, o, sizeof(o));
        if (!strcmp(o, "OK:1")) a->ok++;
    }
    return NULL;
}

// P2.8: pacchetti MySQL di 16 MB e più spezzati (0xFFFFFF + resto, sequenze consecutive)
static void check_packet_split(void) {
    size_t sizes[] = { 100, 0xFFFFFE, 0xFFFFFF, 0xFFFFFF + 10, 2 * 0xFFFFFF, 2 * 0xFFFFFF + 3 };
    for (size_t t = 0; t < sizeof(sizes) / sizeof(sizes[0]); t++) {
        size_t len = sizes[t];
        MwOut o = {0};
        o.seq = 5;
        uint8_t* payload = malloc(len);
        for (size_t i = 0; i < len; i++) payload[i] = (uint8_t)(i * 7 + i / 251);
        mw_begin(&o);
        mw_bytes(&o, payload, len);
        mw_end(&o);
        // ricomposizione come un client
        size_t pos = 0, got = 0;
        uint8_t seq = 5;
        bool ok = !o.oom;
        for (;;) {
            if (pos + 4 > o.n) { ok = false; break; }
            size_t pl = o.p[pos] | (size_t)o.p[pos + 1] << 8 | (size_t)o.p[pos + 2] << 16;
            if (o.p[pos + 3] != seq++) ok = false;
            if (pos + 4 + pl > o.n || memcmp(o.p + pos + 4, payload + got, pl)) { ok = false; break; }
            got += pl;
            pos += 4 + pl;
            if (pl < 0xFFFFFF) break;                         // l'ultimo pacchetto è più corto
        }
        CHECK(ok && got == len && pos == o.n && o.seq == seq, "packet of %zu bytes split and reassembled", len);
        free(payload);
        free(o.p);
    }
}

// N1: un flusso /live aperto (fd dopo le intestazioni e "retry"), -1 se la risposta non è 200
static int sse_post(int port, const char* path, const char* hdr, const char* body, int* status) {
    int fd = connect_to(port);
    char req[2048], b[4096];
    if (body) snprintf(req, sizeof(req), "POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\n%sContent-Type: application/json\r\nContent-Length: %d\r\n"
                                         "Connection: close\r\n\r\n%s", path, hdr ? hdr : "", (int)strlen(body), body);
    else snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n%sConnection: close\r\n\r\n", path, hdr ? hdr : "");
    send(fd, req, strlen(req), 0);
    size_t n = 0;
    *status = 0;
    while (n < sizeof(b) - 1) {
        ssize_t k = recv(fd, b + n, sizeof(b) - 1 - n, 0);
        if (k <= 0) break;
        n += (size_t)k;
        b[n] = 0;
        if (strstr(b, "retry: 2000\n\n") || (strstr(b, "\r\n\r\n") && !strstr(b, " 200 "))) break;
    }
    b[n] = 0;
    sscanf(b, "HTTP/1.1 %d", status);
    if (*status != 200) { close(fd); return -1; }
    return fd;
}
static int sse_open(int port, const char* path, const char* hdr, int* status) { return sse_post(port, path, hdr, NULL, status); }

// legge dal flusso finché compare needle (true) o passano ms; out = quanto letto
static bool sse_wait(int fd, const char* needle, int ms, char* out, size_t on) {
    size_t n = 0;
    out[0] = 0;
    double end = now_ms() + ms;
    while (now_ms() < end && n < on - 1) {
        struct timeval tv = { 0, 100000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ssize_t k = recv(fd, out + n, on - 1 - n, 0);
        if (k == 0) break;
        if (k > 0) { n += (size_t)k; out[n] = 0; if (strstr(out, needle)) return true; }
    }
    return false;
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    check_packet_split();
    signal(SIGPIPE, SIG_IGN);
    char dir[] = "/tmp/svserverXXXXXX";
    if (!mkdtemp(dir)) return 1;
    if (!db_init(dir)) { printf("init: %s\n", db_init_error()); return 1; }

    // file statici
    char sdir[600], path[700];
    snprintf(sdir, sizeof(sdir), "%s/www", dir);
    mkdir(sdir, 0755);
    snprintf(path, sizeof(path), "%s/index.html", sdir);
    FILE* f = fopen(path, "w"); fputs("<h1>ciao</h1>", f); fclose(f);

    char err[256];
    SvServerConfig cfg = { .port = 0, .cors_origin = "http://app.local", .static_dir = sdir, .quiet = true, .max_body = 1 << 20 };
    SvServer* s = sv_server_start(&cfg, err, sizeof(err));
    if (!s) { printf("start: %s\n", err); return 1; }
    int port = sv_server_port(s);
    pthread_t th;
    pthread_create(&th, NULL, run_server, s);

    SvServerConfig cfg2 = { .port = 0, .token = "s3cret", .default_db = "t", .quiet = true, .timeout_ms = 150 };
    SvServer* s2 = sv_server_start(&cfg2, err, sizeof(err));
    if (!s2) { printf("start 2: %s\n", err); return 1; }
    int port2 = sv_server_port(s2);
    pthread_t th2;
    pthread_create(&th2, NULL, run_server, s2);

    Resp r;
    // ── health ──
    r = request(port, "GET", "/api/v1/health", NULL, NULL);
    CHECK(r.status == 200 && resp_ok(&r), "health: %d %s", r.status, r.body);
    resp_free(&r);
    // PD6: le sonde di Kubernetes, senza token anche sul server che lo chiede
    r = request(port, "GET", "/api/v1/healthz", NULL, NULL);
    CHECK(r.status == 200 && resp_ok(&r), "healthz: %d %s", r.status, r.body);
    resp_free(&r);
    r = request(port2, "GET", "/api/v1/readyz", NULL, NULL);
    CHECK(r.status == 200 && resp_ok(&r) && strstr(r.body, "\"engine\":true"), "readyz without a token: %d %s", r.status, r.body);
    resp_free(&r);
    // l'indirizzo base (quello del pannello): un indice, non "unknown endpoint"
    r = request(port, "GET", "/api/v1", NULL, NULL);
    CHECK(r.status == 200 && resp_ok(&r) && strstr(r.body, "\"/api/v1/query\"") && strstr(r.body, "\"/api/v1/databases\""),
          "base address lists the endpoints: %d %.200s", r.status, r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/", NULL, NULL);
    CHECK(r.status == 200 && resp_ok(&r), "base address with a slash: %d", r.status);
    resp_free(&r);

    // ── schema e dati ──
    r = query(port, "{\"sql\":\"CREATE DATABASE t; USE t; CREATE TABLE p (id INT PRIMARY KEY, nome VARCHAR(60), prezzo FLOAT, ok BOOL);"
                    " CREATE TABLE conc (id INT PRIMARY KEY, w INT)\"}");
    CHECK(r.status == 200 && resp_ok(&r), "create: %s", r.body);
    resp_free(&r);

    {   // N1: siti in tempo reale. Un client ascolta /live su t.p, l'altro cancella e cambia: arrivano le righe con la chiave
        r = query(port, "{\"sql\":\"USE t; CREATE TABLE lv (id INT PRIMARY KEY, a INT); CREATE TABLE lk (a INT, b INT, PRIMARY KEY (a, b));"
                        " CREATE TABLE nokey (x INT); INSERT INTO lv VALUES (1,1),(2,2),(3,3),(4,4); INSERT INTO lk VALUES (5,2);"
                        " INSERT INTO nokey VALUES (1)\"}");
        CHECK(r.status == 200 && resp_ok(&r), "live tables: %s", r.body);
        resp_free(&r);
        int st;
        int fd = sse_open(port, "/api/v1/live?tables=t.lv,t.lk,t.nokey", NULL, &st);
        CHECK(fd >= 0, "live stream opens: %d", st);
        char got[8192];
        r = query(port, "{\"database\":\"t\",\"sql\":\"DELETE FROM lv WHERE id = 2\"}");
        resp_free(&r);
        CHECK(sse_wait(fd, "\"op\":\"D\",\"table\":\"t.lv\",\"key\":\"2\"", 3000, got, sizeof(got)) && strstr(got, "event: rows"),
              "the other client hears the delete: %s", got);
        // la seconda eliminazione non trova nulla (0 righe): nessun evento; UPDATE della chiave = D + I, UPDATE semplice = U
        r = query(port, "{\"database\":\"t\",\"sql\":\"DELETE FROM lv WHERE id = 2; UPDATE lv SET a = 9 WHERE id = 3;"
                        " UPDATE lv SET id = 40 WHERE id = 4; DELETE FROM lk; BEGIN; UPDATE nokey SET x = 2; UPDATE nokey SET x = 3; COMMIT\"}");
        CHECK(resp_ok(&r), "changes: %s", r.body);
        resp_free(&r);
        CHECK(sse_wait(fd, "\"op\":\"T\",\"table\":\"t.nokey\"}", 3000, got, sizeof(got)), "no key = table changed: %s", got);
        CHECK(strstr(got, "\"op\":\"U\",\"table\":\"t.lv\",\"key\":\"3\"") && strstr(got, "\"op\":\"D\",\"table\":\"t.lv\",\"key\":\"4\"") &&
              strstr(got, "\"op\":\"I\",\"table\":\"t.lv\",\"key\":\"40\"") && strstr(got, "\"key\":\"5,2\"") &&
              !strstr(got, "\"key\":\"2\""),
              "row events, composite key, one T: %s", got);
        {   // T non si ripete nella stessa transazione
            const char* t1 = strstr(got, "t.nokey");
            CHECK(t1 && !strstr(t1 + 1, "t.nokey"), "one T per table and transaction: %s", got);
        }
        // ROLLBACK e ROLLBACK TO SAVEPOINT: solo quello che resta arriva
        r = query(port, "{\"database\":\"t\",\"sql\":\"BEGIN; DELETE FROM lv WHERE id = 1; ROLLBACK;"
                        " BEGIN; INSERT INTO lv VALUES (7,7); SAVEPOINT s; INSERT INTO lv VALUES (8,8); ROLLBACK TO SAVEPOINT s; COMMIT\"}");
        CHECK(resp_ok(&r), "rollbacks: %s", r.body);
        resp_free(&r);
        CHECK(sse_wait(fd, "\"key\":\"7\"", 3000, got, sizeof(got)) && !strstr(got, "\"key\":\"1\"") && !strstr(got, "\"key\":\"8\""),
              "rolled back rows are not sent: %s", got);
        // una tabella non chiesta non arriva
        r = query(port, "{\"database\":\"t\",\"sql\":\"INSERT INTO conc VALUES (900, 1); DELETE FROM conc WHERE id = 900\"}");
        resp_free(&r);
        CHECK(!sse_wait(fd, "t.conc", 600, got, sizeof(got)), "other tables stay out: %s", got);
        close(fd);
        r = request(port, "GET", "/api/v1/live?tables=nodot", NULL, NULL);
        CHECK(r.status == 400, "table without database: %d %s", r.status, r.body);
        resp_free(&r);
        r = request(port, "GET", "/api/v1/live.js", NULL, NULL);
        CHECK(r.status == 200 && strstr(r.body, "SegVaultLive") && strstr(r.body, "sv-removing"), "live.js: %d", r.status);
        resp_free(&r);
        r = query(port, "{\"sql\":\"DROP TABLE t.lv; DROP TABLE t.lk; DROP TABLE t.nokey\"}");
        resp_free(&r);
    }
    {   // RT1: query reattiva. La pagina riceve il risultato e di nuovo solo quando cambia
        r = query(port, "{\"sql\":\"USE t; CREATE TABLE rq (id INT PRIMARY KEY, room INT, msg VARCHAR(20)); INSERT INTO rq VALUES (1,1,'a'),(2,2,'b')\"}");
        CHECK(resp_ok(&r), "rq: %s", r.body);
        resp_free(&r);
        int st;
        char got[8192];
        int fd = sse_post(port, "/api/v1/live", NULL,
                          "{\"database\":\"t\",\"sql\":\"SELECT id, msg FROM rq WHERE room = ? ORDER BY id\",\"params\":[1],\"rows\":\"objects\"}", &st);
        CHECK(fd >= 0, "live query opens: %d", st);
        CHECK(sse_wait(fd, "\n\n", 3000, got, sizeof(got)) && strstr(got, "event: result\ndata: {\"ok\":true") &&
              strstr(got, "\"msg\":\"a\"") && !strstr(got, "\"b\""), "first result: %s", got);
        r = query(port, "{\"database\":\"t\",\"sql\":\"INSERT INTO rq VALUES (3,1,'c')\"}");
        resp_free(&r);
        CHECK(sse_wait(fd, "\"msg\":\"c\"", 3000, got, sizeof(got)) && strstr(got, "\"msg\":\"a\""), "new row in the result: %s", got);
        r = query(port, "{\"database\":\"t\",\"sql\":\"INSERT INTO rq VALUES (4,2,'d'); INSERT INTO conc VALUES (901, 1)\"}");
        resp_free(&r);
        CHECK(!sse_wait(fd, "event: result", 700, got, sizeof(got)), "same result is not sent again: %s", got);
        r = query(port, "{\"database\":\"t\",\"sql\":\"DELETE FROM rq WHERE id = 1\"}");
        resp_free(&r);
        CHECK(sse_wait(fd, "\n\n", 3000, got, sizeof(got)) && strstr(got, "\"msg\":\"c\"") && !strstr(got, "\"msg\":\"a\""),
              "deleted row leaves the result: %s", got);
        close(fd);
        fd = sse_post(port, "/api/v1/live", NULL, "{\"database\":\"t\",\"sql\":\"DELETE FROM rq\"}", &st);
        CHECK(fd < 0 && st == 400, "a live query must be a read: %d", st);
        fd = sse_post(port, "/api/v1/live", NULL, "{\"database\":\"t\",\"sql\":\"SELECT 1; DELETE FROM rq\"}", &st);
        CHECK(fd < 0 && st == 400, "no write after the read: %d", st);
        r = query(port, "{\"sql\":\"SELECT COUNT(*) FROM t.rq; DROP TABLE t.rq; DELETE FROM t.conc WHERE id = 901\"}");
        CHECK(resp_ok(&r) && strstr(r.body, "[[3]]"), "rq untouched: %s", r.body);
        resp_free(&r);
    }

    // tutti i tipi, stringhe con apici, backslash, a capo e unicode, via parametri
    r = query(port, "{\"database\":\"t\",\"sql\":\"INSERT INTO p VALUES (?, ?, ?, ?), (?, ?, ?, ?)\","
                    "\"params\":[1, \"l'acqua \\\\ \\\"x\\\"\\n\\u00e8 \\ud83d\\ude00\", 1.25, true, 2, null, -3, false]}");
    CHECK(r.status == 200 && resp_ok(&r), "insert params: %s", r.body);
    resp_free(&r);

    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT id, nome, prezzo, ok FROM p ORDER BY id\"}");
    CHECK(r.status == 200 && resp_ok(&r), "select: %s", r.body);
    const JsonVal* c = cell_at(&r, 0, 0, 1);
    CHECK(c && c->type == JSON_STRING && !strcmp(c->str, "l'acqua \\ \"x\"\n\xc3\xa8 \xf0\x9f\x98\x80"), "string roundtrip: %s", r.body);
    c = cell_at(&r, 0, 0, 0);  CHECK(c && c->type == JSON_NUMBER && c->number == 1, "int cell");
    c = cell_at(&r, 0, 0, 2);  CHECK(c && c->type == JSON_NUMBER && c->number == 1.25, "float cell: %s", r.body);
    c = cell_at(&r, 0, 0, 3);  CHECK(c && c->type == JSON_BOOL && c->boolean, "bool cell: %s", r.body);
    c = cell_at(&r, 0, 1, 1);  CHECK(c && c->type == JSON_NULL, "null cell");
    c = cell_at(&r, 0, 1, 2);  CHECK(c && c->type == JSON_NUMBER && c->number == -3, "negative param");
    const JsonVal* cols = json_get(&json_get(r.json, "results")->items[0], "columns");
    CHECK(cols && cols->count == 4 && !strcmp(json_get(&cols->items[1], "name")->str, "nome"), "columns");
    resp_free(&r);

    // righe come oggetti
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT id, nome FROM p WHERE id = 2\",\"rows\":\"objects\"}");
    CHECK(resp_ok(&r) && strstr(r.body, "\"rows\":[{\"id\":2,\"nome\":null}]"), "rows as objects: %s", r.body);
    resp_free(&r);

    // ── parametri: injection, '?' in stringhe e commenti, numero sbagliato ──
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p WHERE nome = ?\",\"params\":[\"x'; DROP TABLE p; --\"]}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(resp_ok(&r) && c && c->number == 0, "injection is a plain string: %s", r.body);
    resp_free(&r);
    {   // la voce si scrive dopo la risposta: si aspetta che arrivi (sotto carico può tardare un attimo)
        SvLogEntry last;
        int got = 0;
        for (int w = 0; w < 200; w++) {
            got = sv_server_recent(s, &last, 1);
            if (got == 1 && strstr(last.detail, "nome = ?")) break;
            usleep(5000);
        }
        CHECK(got == 1 && strstr(last.detail, "nome = ?") && !strstr(last.detail, "DROP"),
              "log shows the SQL with '?', not the parameter values: %s", last.detail);
    }
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT '?' -- ?\\n, id - ? /* ? */ FROM p WHERE id = 1\",\"params\":[-5]}");
    c = cell_at(&r, 0, 0, 1);
    const JsonVal* c0 = cell_at(&r, 0, 0, 0);
    CHECK(resp_ok(&r) && c && c->number == 6 && c0 && !strcmp(c0->str, "?"), "placeholders outside strings/comments: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT ? , ?\",\"params\":[1]}");
    CHECK(r.status == 400 && !resp_ok(&r) && strstr(err_msg(&r), "placeholders"), "too few params: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT 1\",\"params\":[1]}");
    CHECK(r.status == 400, "too many params: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT ?\",\"params\":[[1]]}");
    CHECK(r.status == 400, "array param rejected: %s", r.body);
    resp_free(&r);

    // ── errori SQL: statement e riga ──
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT 1;\\nSELECT * FROM nonesiste\"}");
    const JsonVal* st = json_get(json_get(r.json, "error"), "statement");
    const JsonVal* ln = json_get(json_get(r.json, "error"), "line");
    CHECK(r.status == 400 && st && st->number == 1 && ln && ln->number == 2 && json_get(r.json, "results")->count == 1,
          "sql error position: %s", r.body);
    resp_free(&r);
    // DI4: un errore di sintassi dà riga e colonna del punto esatto, non l'inizio dello statement
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT 1;\\nSELECT id\\n  FROM p WHERE id = = 2\"}");
    ln = json_get(json_get(r.json, "error"), "line");
    const JsonVal* col = json_get(json_get(r.json, "error"), "column");
    CHECK(r.status == 400 && ln && ln->number == 3 && col && col->number == 21, "syntax error line/column: %s", r.body);
    resp_free(&r);

    // ── transazioni ──
    r = query(port, "{\"database\":\"t\",\"transaction\":true,\"sql\":\"INSERT INTO p VALUES (3,'a',1,TRUE); INSERT INTO p VALUES (3,'b',1,TRUE)\"}");
    CHECK(r.status == 400, "tx duplicate: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(c && c->number == 2, "transaction:true rolled back everything: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"BEGIN; DELETE FROM p\"}");
    CHECK(resp_ok(&r) && json_get(r.json, "warning"), "open tx warning: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(c && c->number == 2, "open transaction rolled back: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"transaction\":true,\"sql\":\"INSERT INTO p VALUES (3,'c',2,TRUE); UPDATE p SET prezzo = prezzo * 2 WHERE id = 3\"}");
    CHECK(resp_ok(&r), "tx commit: %s", r.body);
    resp_free(&r);

    // regressione: dopo 64 transazioni "transaction": true veniva rifiutato per sempre
    {
        int ok_n = 0;
        for (int i = 0; i < 100; i++) {
            r = query(port, "{\"database\":\"t\",\"transaction\":true,\"sql\":\"UPDATE p SET prezzo = prezzo + 0 WHERE id = 3\"}");
            if (resp_ok(&r)) ok_n++;
            resp_free(&r);
        }
        CHECK(ok_n == 100, "100 transactions in a row: %d ok", ok_n);
    }

    // testo lungo come parametro (oltre i vecchi 511 byte), con apici e backslash
    {
        char* big = malloc(5000);
        int k = sprintf(big, "{\"database\":\"t\",\"sql\":\"CREATE TABLE lungo (s TEXT); INSERT INTO lungo VALUES (?); "
                             "SELECT LENGTH(s), RIGHT(s, 3) FROM lungo\",\"params\":[\"");
        for (int i = 0; i < 2000; i++) big[k++] = "ab'\\"[i % 3 == 2 ? (i % 2 ? 2 : 3) : i % 2] == '\\' ? 'x' : "ab'"[i % 3];
        k += sprintf(big + k, "end\"]}");
        r = query(port, big);
        c = cell_at(&r, 2, 0, 0);
        const JsonVal* c2 = cell_at(&r, 2, 0, 1);
        CHECK(resp_ok(&r) && c && c->number == 2003 && c2 && !strcmp(c2->str, "end"), "long text param: %.300s", r.body);
        resp_free(&r);
        free(big);
    }

    // id generato da AUTO_INCREMENT e valori di default nel catalogo
    r = query(port, "{\"database\":\"t\",\"sql\":\"CREATE TABLE gen (id INT PRIMARY KEY AUTO_INCREMENT, v INT DEFAULT 7); "
                    "INSERT INTO gen (v) VALUES (1), (2); INSERT INTO gen (v) VALUES (3)\"}");
    {
        const JsonVal* rs1 = json_get(r.json, "results");
        const JsonVal* li1 = rs1 && rs1->count == 3 ? json_get(&rs1->items[1], "last_insert_id") : NULL;
        const JsonVal* li2 = rs1 && rs1->count == 3 ? json_get(&rs1->items[2], "last_insert_id") : NULL;
        CHECK(li1 && li1->number == 1 && li2 && li2->number == 3, "last_insert_id (first id of the statement, as MySQL): %s", r.body);
    }
    resp_free(&r);
    // P0.8: byte 0x00 attraverso l'API HTTP (parametro "\u0000" e risultato "\u0000")
    r = query(port, "{\"database\":\"t\",\"sql\":\"CREATE TABLE binh (id INT PRIMARY KEY, b BLOB); "
                    "INSERT INTO binh VALUES (1, ?); SELECT LENGTH(b), HEX(b), b FROM binh\",\"params\":[\"a\\u0000b\\u0000\"]}");
    {
        const JsonVal* rs1 = json_get(r.json, "results");
        const JsonVal* rows = rs1 && rs1->count == 3 ? json_get(&rs1->items[2], "rows") : NULL;
        const JsonVal* row = rows && rows->count == 1 ? &rows->items[0] : NULL;
        const JsonVal* bl = row && row->type == JSON_ARRAY && row->count == 3 ? &row->items[2] : NULL;
        CHECK(resp_ok(&r) && strstr(r.body, "[4,\"61006200\",\"a\\u0000b\\u0000\"]") && bl && bl->type == JSON_STRING && bl->len == 4 &&
              !memcmp(bl->str, "a\0b\0", 4), "NUL bytes through the HTTP API: %s", r.body);
    }
    resp_free(&r);
    // P2.12: id oltre 2^31 restituito intero (prima: troncato a 32 bit, o assente)
    r = query(port, "{\"database\":\"t\",\"sql\":\"CREATE TABLE gen64 (id BIGINT PRIMARY KEY AUTO_INCREMENT, v INT) AUTO_INCREMENT = 3000000000; "
                    "INSERT INTO gen64 (v) VALUES (1)\"}");
    CHECK(resp_ok(&r) && strstr(r.body, "\"last_insert_id\":3000000000"), "64-bit last_insert_id: %s", r.body);
    resp_free(&r);
    // P2.12: max_rows + cursore. 25 righe a pagine da 10: 10 + next, 10 + next, 5 senza next, poi il cursore non c'è più
    r = query(port, "{\"database\":\"t\",\"sql\":\"CREATE TABLE pg (id INT PRIMARY KEY); "
                    "INSERT INTO pg SELECT * FROM GENERATE_SERIES(1, 25)\"}");
    CHECK(resp_ok(&r), "pagination table: %s", r.body);
    resp_free(&r);
    {
        char next[64] = "", body[200];
        int got = 0, pages = 0, last_id = 0;
        r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT id FROM pg ORDER BY id\",\"max_rows\":10,\"rows\":\"arrays\"}");
        for (;;) {
            const JsonVal* res0 = r.json && json_get(r.json, "results") ? &json_get(r.json, "results")->items[0] : NULL;
            const JsonVal* rows = res0 ? json_get(res0, "rows") : NULL;
            const JsonVal* nx = res0 ? json_get(res0, "next") : NULL;
            if (!rows) break;
            pages++;
            for (int i = 0; i < rows->count; i++) { got++; last_id = (int)rows->items[i].items[0].number; }
            CHECK(rows->count == (pages < 3 ? 10 : 5), "page %d has %d rows", pages, rows->count);
            if (!nx || nx->type != JSON_STRING) { next[0] = '\0'; break; }
            snprintf(next, sizeof(next), "%s", nx->str);
            resp_free(&r);
            snprintf(body, sizeof(body), "{\"cursor\":\"%s\",\"max_rows\":10}", next);
            r = query(port, body);
        }
        resp_free(&r);
        CHECK(got == 25 && pages == 3 && last_id == 25, "25 rows in 3 pages through the cursor: %d rows, %d pages, last %d", got, pages, last_id);
        snprintf(body, sizeof(body), "{\"cursor\":\"%s\"}", "0123456789abcdef0123456789abcdef");
        r = query(port, body);
        CHECK(r.status == 404, "unknown cursor: %d", r.status);
        resp_free(&r);
        // il resto in una volta: senza max_rows nella richiesta del cursore
        r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT id FROM pg\",\"max_rows\":20}");
        const JsonVal* res0 = r.json && json_get(r.json, "results") ? &json_get(r.json, "results")->items[0] : NULL;
        const JsonVal* nx = res0 ? json_get(res0, "next") : NULL;
        const JsonVal* left = res0 ? json_get(res0, "rows_left") : NULL;
        CHECK(nx && left && left->number == 5, "rows_left: %s", r.body);
        if (nx) snprintf(next, sizeof(next), "%s", nx->str);
        resp_free(&r);
        snprintf(body, sizeof(body), "{\"cursor\":\"%s\"}", next);
        r = query(port, body);
        res0 = r.json && json_get(r.json, "results") ? &json_get(r.json, "results")->items[0] : NULL;
        CHECK(res0 && json_get(res0, "row_count")->number == 5 && !json_get(res0, "next"), "rest of the cursor: %s", r.body);
        resp_free(&r);
        // senza max_rows nessun cursore (come prima)
        r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT id FROM pg\"}");
        CHECK(resp_ok(&r) && strstr(r.body, "\"row_count\":25") && !strstr(r.body, "\"next\""), "no max_rows: whole result");
        resp_free(&r);
    }
    // P2.12: interi oltre 2^53 come stringhe se chiesto (JavaScript li arrotonderebbe)
    r = query(port, "{\"sql\":\"SELECT 9007199254740993 AS big, 9007199254740991 AS ok, -9223372036854775807 AS neg\",\"big_ints\":\"string\"}");
    CHECK(resp_ok(&r) && strstr(r.body, "[\"9007199254740993\",9007199254740991,\"-9223372036854775807\"]"), "big_ints as strings: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"sql\":\"SELECT 9007199254740993 AS big\"}");
    CHECK(resp_ok(&r) && strstr(r.body, "[[9007199254740993]]"), "big_ints default: numbers: %s", r.body);
    resp_free(&r);
    // P2.12: /metrics nel formato di Prometheus: ogni riga è un commento HELP / TYPE o "nome{etichette} valore";
    // gli istogrammi sono cumulativi e +Inf = _count
    r = request(port, "GET", "/api/v1/metrics", NULL, NULL);
    {
        bool fmt = r.status == 200 && r.body && strstr(r.body, "segvault_requests_total{service=\"api\",code=\"2xx\"}") &&
                   strstr(r.body, "segvault_buffer_pool_hits_total ") && strstr(r.body, "\nsegvault_slow_queries_total ") && strstr(r.body, "segvault_lock_waits_total ") &&
                   strstr(r.body, "# TYPE segvault_request_duration_seconds histogram");
        char bad[200] = "";
        unsigned long long prev = 0, inf = 0, cnt = 0;
        for (char* line = r.body; fmt && line && *line; ) {
            char* nl = strchr(line, '\n');
            if (!nl) { snprintf(bad, sizeof(bad), "no final newline"); fmt = false; break; }
            *nl = '\0';
            if (line[0] == '#') {
                if (strncmp(line, "# HELP segvault_", 16) && strncmp(line, "# TYPE segvault_", 16)) { snprintf(bad, sizeof(bad), "%s", line); fmt = false; }
            } else {
                const char* p = line;
                if (!(isalpha((unsigned char)*p) || *p == '_')) fmt = false;
                while (isalnum((unsigned char)*p) || *p == '_' || *p == ':') p++;
                if (*p == '{') {
                    p++;
                    while (fmt && *p != '}') {
                        while (isalnum((unsigned char)*p) || *p == '_') p++;
                        if (*p++ != '=' || *p++ != '"') { fmt = false; break; }
                        while (*p && *p != '"') p++;
                        if (*p++ != '"') { fmt = false; break; }
                        if (*p == ',') p++;
                    }
                    if (fmt) p++;
                }
                char* e;
                if (fmt && (*p != ' ' || (strtod(p + 1, &e), *e != '\0'))) fmt = false;
                if (!fmt) snprintf(bad, sizeof(bad), "%s", line);
                if (strstr(line, "_bucket{service=\"api\"")) {
                    unsigned long long v = strtoull(strrchr(line, ' ') + 1, NULL, 10);
                    if (v < prev) { fmt = false; snprintf(bad, sizeof(bad), "not cumulative: %s", line); }
                    prev = v;
                    if (strstr(line, "le=\"+Inf\"")) inf = v;
                }
                if (strstr(line, "duration_seconds_count{service=\"api\"}")) cnt = strtoull(strrchr(line, ' ') + 1, NULL, 10);
            }
            *nl = '\n';
            line = nl + 1;
        }
        CHECK(fmt && inf > 0 && inf == cnt, "Prometheus text format: %s (inf %llu, count %llu)", bad, inf, cnt);
    }
    resp_free(&r);
    r = request(port, "GET", "/api/v1/databases/t/tables/gen", NULL, NULL);
    CHECK(r.body && strstr(r.body, "\"default\":\"7\""), "column default: %s", r.body);
    resp_free(&r);

    // ── endpoint salvati ──
    r = query(port, "{\"database\":\"t\",\"sql\":\"CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, sql TEXT NOT NULL, "
                    "access VARCHAR(10) NOT NULL DEFAULT 'token', description VARCHAR(200)); "
                    "INSERT INTO api_endpoints VALUES ('economici', 'SELECT id, nome FROM p WHERE prezzo < :max ORDER BY id', 'public', 'Cheap products'), "
                    "('per_nome', 'SELECT id FROM p WHERE nome = :nome', 'public', NULL), "
                    "('aggiungi', 'INSERT INTO p (id, nome, prezzo, ok) VALUES (:id, :nome, :prezzo, TRUE); SELECT COUNT(*) AS n FROM p', 'token', NULL), "
                    "('rotto', 'INSERT INTO p (id, nome, prezzo, ok) VALUES (90, ''a'', 1, TRUE); INSERT INTO p (id, nome, prezzo, ok) VALUES (90, ''b'', 1, TRUE)', 'public', NULL)\"}");
    CHECK(resp_ok(&r), "create endpoints: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints/economici?database=t&max=0", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"rows\":[{\"id\":2,\"nome\":null}]"), "public endpoint, GET param: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints/economici?database=t", NULL, NULL);
    CHECK(r.status == 400 && strstr(err_msg(&r), "missing parameter :max"), "missing param: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints/per_nome?database=t&nome=x%27%20OR%20%271%27%3D%271", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"rows\":[]"), "injection through an endpoint parameter: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints/nope?database=t", NULL, NULL);
    CHECK(r.status == 404, "unknown endpoint: %d", r.status);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints/rotto?database=t", NULL, NULL);
    CHECK(r.status == 400, "failing endpoint: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p WHERE id = 90\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(c && c->number == 0, "endpoint is atomic: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/endpoints?database=t", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"name\":\"aggiungi\"") && strstr(r.body, "\"access\":\"public\""), "endpoint list: %s", r.body);
    resp_free(&r);
    // con il token (secondo server): i pubblici senza token e da qualsiasi origine, gli altri no
    r = request(port2, "GET", "/api/v1/endpoints/economici?max=2", "Origin: http://altro.sito\r\n", NULL);
    CHECK(r.status == 200, "public endpoint without token, foreign origin: %d %s", r.status, r.body);
    resp_free(&r);
    {
        int fd = connect_to(port2);
        const char* q = "GET /api/v1/endpoints/economici?max=2 HTTP/1.1\r\nHost: localhost\r\nOrigin: http://altro.sito\r\nConnection: close\r\n\r\n";
        send_str(fd, q, strlen(q));
        char b[2048]; size_t got = 0; ssize_t g;
        while (got < sizeof(b) - 1 && (g = recv(fd, b + got, sizeof(b) - 1 - got, 0)) > 0) got += (size_t)g;
        b[got] = '\0';
        CHECK(strstr(b, "Access-Control-Allow-Origin: *"), "public endpoint CORS header: %s", b);
        close(fd);
    }
    r = request(port2, "POST", "/api/v1/endpoints/aggiungi", "Content-Type: application/json\r\n", "{\"id\":70,\"nome\":\"x\",\"prezzo\":1}");
    CHECK(r.status == 401, "token endpoint without token: %d", r.status);
    resp_free(&r);
    r = request(port2, "POST", "/api/v1/endpoints/aggiungi", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n",
                "{\"id\":70,\"nome\":\"l'olio\",\"prezzo\":4.5}");
    CHECK(resp_ok(&r) && strstr(r.body, "\"n\":"), "token endpoint, JSON params: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT nome FROM p WHERE id = 70; DELETE FROM p WHERE id = 70\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(c && c->type == JSON_STRING && !strcmp(c->str, "l'olio"), "value bound by the endpoint: %s", r.body);
    resp_free(&r);

    // ── corpo text/plain ──
    r = request(port, "POST", "/api/v1/query?database=t", "Content-Type: text/plain\r\n", "SELECT prezzo FROM p WHERE id = 3");
    c = cell_at(&r, 0, 0, 0);
    CHECK(resp_ok(&r) && c && c->number == 4, "text/plain: %s", r.body);
    resp_free(&r);

    // ── catalogo ──
    r = request(port, "GET", "/api/v1/databases", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"t\""), "databases: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/databases/t/tables", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"conc\""), "tables: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/databases/t/tables/p", NULL, NULL);
    CHECK(resp_ok(&r) && strstr(r.body, "\"primary_key\":true") && strstr(r.body, "CREATE TABLE"), "table: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/databases/t/tables/nope", NULL, NULL);
    CHECK(r.status == 404, "missing table: %d", r.status);
    resp_free(&r);

    // ── errori HTTP ──
    r = query(port, "{\"sql\": ");
    CHECK(r.status == 400 && strstr(err_msg(&r), "invalid JSON"), "bad json: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t\"}");
    CHECK(r.status == 400, "missing sql: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"database\":\"t; DROP\",\"sql\":\"SELECT 1\"}");
    CHECK(r.status == 400, "bad database name: %s", r.body);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/query", NULL, NULL);
    CHECK(r.status == 405, "GET query: %d", r.status);
    resp_free(&r);
    r = request(port, "GET", "/api/v1/nope", NULL, NULL);
    CHECK(r.status == 404, "unknown endpoint: %d", r.status);
    resp_free(&r);
    r = request(port, "POST", "/api/v1/query", "Content-Type: image/png\r\n", "x");
    CHECK(r.status == 415, "content type: %d", r.status);
    resp_free(&r);
    r = request(port, "POST", "/api/v1/query", "Content-Type: application/json\r\n", NULL);
    CHECK(r.status == 411, "no content-length: %d", r.status);
    resp_free(&r);
    {
        char big[256];
        int fd = connect_to(port);
        int n = snprintf(big, sizeof(big), "POST /api/v1/query HTTP/1.1\r\nContent-Length: %d\r\n\r\n", 2 << 20);
        send_str(fd, big, (size_t)n);
        char* buf = NULL; size_t len = 0, cap = 0;
        r = read_resp(fd, &buf, &len, &cap);
        CHECK(r.status == 413, "body too large: %d", r.status);
        resp_free(&r); free(buf); close(fd);
    }

    // ── CORS ──
    r = request(port, "OPTIONS", "/api/v1/query", "Origin: http://app.local\r\n", NULL);
    CHECK(r.status == 204, "preflight: %d", r.status);
    resp_free(&r);
    {
        int fd = connect_to(port);
        const char* q = "GET /api/v1/health HTTP/1.1\r\nOrigin: http://app.local\r\nConnection: close\r\n\r\n";
        send_str(fd, q, strlen(q));
        char b[2048]; size_t got = 0; ssize_t g;
        while (got < sizeof(b) - 1 && (g = recv(fd, b + got, sizeof(b) - 1 - got, 0)) > 0) got += (size_t)g;
        b[got] = '\0';
        CHECK(strstr(b, "Access-Control-Allow-Origin: http://app.local"), "cors header: %s", b);
        close(fd);
    }

    // ── siti non ammessi: niente esecuzione (CSRF con text/plain, DNS rebinding) ──
    r = request(port, "POST", "/api/v1/query?database=t", "Content-Type: text/plain\r\nOrigin: http://evil.example\r\n",
                "DELETE FROM p");
    CHECK(r.status == 403, "foreign origin rejected: %d %s", r.status, r.body);
    resp_free(&r);
    {
        int fd = connect_to(port);
        const char* q = "POST /api/v1/query?database=t HTTP/1.1\r\nHost: evil.example:8484\r\nContent-Type: text/plain\r\n"
                        "Content-Length: 13\r\nConnection: close\r\n\r\nDELETE FROM p";
        send_str(fd, q, strlen(q));
        char* buf = NULL; size_t len = 0, cap = 0;
        r = read_resp(fd, &buf, &len, &cap);
        CHECK(r.status == 403, "rebinding host rejected: %d", r.status);
        resp_free(&r); free(buf); close(fd);
    }
    {
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "Origin: http://localhost:%d\r\nContent-Type: application/json\r\n", port);
        int fd = connect_to(port);
        char q[512];
        const char* body = "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p\"}";
        snprintf(q, sizeof(q), "POST /api/v1/query HTTP/1.1\r\nHost: localhost:%d\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                 port, hdr, strlen(body), body);
        send_str(fd, q, strlen(q));
        char* buf = NULL; size_t len = 0, cap = 0;
        r = read_resp(fd, &buf, &len, &cap);
        c = cell_at(&r, 0, 0, 0);
        CHECK(r.status == 200 && c && c->number == 3, "same origin allowed, nothing deleted: %d %s", r.status, r.body);
        resp_free(&r); free(buf); close(fd);
    }

    // ── keep-alive e pipelining: tre richieste in un solo invio ──
    {
        int fd = connect_to(port);
        const char* body = "{\"sql\":\"SELECT 7\"}";
        char one[512], all[2048] = "";
        snprintf(one, sizeof(one), "POST /api/v1/query HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(body), body);
        for (int i = 0; i < 3; i++) strcat(all, one);
        send_str(fd, all, strlen(all));
        char* buf = NULL; size_t len = 0, cap = 0;
        for (int i = 0; i < 3; i++) {
            r = read_resp(fd, &buf, &len, &cap);
            c = cell_at(&r, 0, 0, 0);
            CHECK(r.status == 200 && c && c->number == 7, "pipelined %d: %s", i, r.body);
            resp_free(&r);
        }
        free(buf);
        close(fd);
    }

    // ── file statici ──
    r = request(port, "GET", "/", NULL, NULL);
    CHECK(r.status == 200 && r.body && !strcmp(r.body, "<h1>ciao</h1>"), "static index: %d", r.status);
    resp_free(&r);
    r = request(port, "GET", "/../../etc/passwd", NULL, NULL);
    CHECK(r.status == 404, "path traversal blocked: %d", r.status);
    resp_free(&r);
    r = request(port, "GET", "/%2e%2e/%2e%2e/etc/passwd", NULL, NULL);
    CHECK(r.status == 404, "encoded traversal blocked: %d", r.status);
    resp_free(&r);

    // ── una richiesta non cambia il database corrente delle successive ──
    r = query(port, "{\"sql\":\"CREATE DATABASE t2; USE t2\"}");
    CHECK(resp_ok(&r), "create t2: %s", r.body);
    resp_free(&r);
    r = query(port, "{\"sql\":\"SELECT COUNT(*) FROM p\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(resp_ok(&r) && c && c->number == 3, "current database restored after USE: %s", r.body);
    resp_free(&r);

    // ── stato e registro ──
    r = request(port, "GET", "/api/v1/status", NULL, NULL);
    const JsonVal* nreq = json_get(r.json, "requests");
    CHECK(resp_ok(&r) && nreq && nreq->number > 10, "status: %s", r.body);
    resp_free(&r);
    {
        SvLogEntry log[3];
        int n = sv_server_recent(s, log, 3);
        // la voce si scrive dopo l'invio della risposta: può arrivare un attimo dopo
        for (int w = 0; w < 100 && !(n == 3 && !strcmp(log[0].path, "/api/v1/status")); w++) { usleep(10000); n = sv_server_recent(s, log, 3); }
        CHECK(n == 3 && !strcmp(log[0].path, "/api/v1/status") && strstr(log[1].detail, "SELECT COUNT(*) FROM p")
              && !strcmp(log[0].client, "127.0.0.1") && log[0].seq == log[1].seq + 1, "recent log: %d %s %s", n, log[0].path, log[1].detail);
        SvStats svst;
        sv_server_stats(s, &svst);
        CHECK(svst.requests >= 30 && svst.errors >= 10 && svst.rows_sent > 0, "stats: %lld %lld %lld", svst.requests, svst.errors, svst.rows_sent);
    }

    // ── token e database di default (secondo server) ──
    r = request(port2, "GET", "/api/v1/health", NULL, NULL);
    CHECK(r.status == 200, "health without token: %d", r.status);
    resp_free(&r);
    r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\n", "{\"sql\":\"SELECT 1\"}");
    CHECK(r.status == 401, "no token: %d", r.status);
    resp_free(&r);
    r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer wrong\r\n", "{\"sql\":\"SELECT 1\"}");
    CHECK(r.status == 401, "wrong token: %d", r.status);
    resp_free(&r);
    r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n", "{\"sql\":\"SELECT COUNT(*) FROM p\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(r.status == 200 && c && c->number == 3, "token + default database: %s", r.body);
    resp_free(&r);

    // ── concorrenza ──
    g_port = port;
    pthread_t w[8];
    for (long i = 0; i < 8; i++) pthread_create(&w[i], NULL, writer, (void*)i);
    for (int i = 0; i < 8; i++) pthread_join(w[i], NULL);
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM conc\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(c && c->number == 200, "concurrent inserts: %s", r.body);
    resp_free(&r);

    // ── timeout: una query troppo lunga viene fermata e il server resta utilizzabile ──
    r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n",
                "{\"sql\":\"CREATE TABLE big (id INT, w INT); INSERT INTO big SELECT a.id * 10000 + b.id, a.w FROM conc a, conc b;"
                " SELECT COUNT(*) FROM big a WHERE (SELECT COUNT(*) FROM big b WHERE b.w > a.w + b.id % 7) > 0\"}");
    CHECK(r.status == 400 && strstr(err_msg(&r), "longer than"), "timeout: %s", r.body);
    resp_free(&r);
    r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n", "{\"sql\":\"SELECT 5\"}");
    c = cell_at(&r, 0, 0, 0);
    CHECK(resp_ok(&r) && c && c->number == 5, "after timeout: %s", r.body);
    resp_free(&r);

    // ── risultato grande: JSON valido ──
    r = query(port, "{\"database\":\"t\",\"sql\":\"SELECT a.id, b.id, a.w FROM conc a, conc b\"}");
    const JsonVal* rs0 = json_get(r.json, "results");
    const JsonVal* rc = rs0 && rs0->count ? json_get(&rs0->items[0], "row_count") : NULL;
    CHECK(r.json && rc && rc->number == 40000, "large result parses: status %d", r.status);
    resp_free(&r);

    // ── sessioni: stato e transazioni che durano più richieste; gli altri aspettano il COMMIT ──
    {
        r = request(port2, "POST", "/api/v1/sessions", "Authorization: Bearer s3cret\r\n", "");
        const JsonVal* sid = json_get(r.json, "session");
        char id[64] = "";
        if (sid && sid->str) snprintf(id, sizeof(id), "%s", sid->str);
        CHECK(r.status == 200 && strlen(id) == 32, "new session: %s", r.body);
        resp_free(&r);
        char hdr[256];
        snprintf(hdr, sizeof(hdr), "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\nX-SegVault-Session: %s\r\n", id);
        r = request(port2, "POST", "/api/v1/query", hdr, "{\"sql\":\"BEGIN; INSERT INTO conc VALUES (900001, 1)\"}");
        CHECK(resp_ok(&r) && strstr(r.body, "\"in_transaction\":true"), "begin in session: %s", r.body);
        resp_free(&r);
        r = request(port2, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM conc WHERE id = 900001\"}");
        c = cell_at(&r, 0, 0, 0);
        CHECK(resp_ok(&r) && c && c->number == 1, "own uncommitted row visible in the session: %s", r.body);
        resp_free(&r);
        // una richiesta senza sessione non aspetta: legge la versione confermata (MVCC), senza la riga
        g_port = port2;
        pthread_t waiter;
        pthread_create(&waiter, NULL, count_after_commit, NULL);
        pthread_join(waiter, NULL);
        CHECK(g_waiter_done && g_waiter_count == 0, "other request reads the committed version at once: %d", g_waiter_count);
        r = request(port2, "POST", "/api/v1/query", hdr, "{\"sql\":\"COMMIT\"}");
        CHECK(resp_ok(&r) && strstr(r.body, "\"in_transaction\":false"), "commit in a later request: %s", r.body);
        resp_free(&r);
        g_waiter_done = false;
        pthread_create(&waiter, NULL, count_after_commit, NULL);
        pthread_join(waiter, NULL);
        CHECK(g_waiter_count == 1, "after the commit the row is visible: %d", g_waiter_count);
        // il database resta impostato nella sessione; chiusa con una transazione aperta = rollback
        r = request(port2, "POST", "/api/v1/query", hdr, "{\"sql\":\"BEGIN; DELETE FROM conc\"}");
        resp_free(&r);
        char epath[128];
        snprintf(epath, sizeof(epath), "/api/v1/sessions/%s", id);
        r = request(port2, "DELETE", epath, "Authorization: Bearer s3cret\r\n", NULL);
        CHECK(r.status == 200, "delete session: %d %s", r.status, r.body);
        resp_free(&r);
        r = request(port2, "POST", "/api/v1/query", "Content-Type: application/json\r\nAuthorization: Bearer s3cret\r\n",
                    "{\"sql\":\"SELECT COUNT(*) FROM conc WHERE id = 900001\"}");
        c = cell_at(&r, 0, 0, 0);
        CHECK(resp_ok(&r) && c && c->number == 1, "closing the session rolled back its delete: %s", r.body);
        resp_free(&r);
        r = request(port2, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT 1\"}");
        CHECK(r.status == 404, "closed session: %d", r.status);
        resp_free(&r);
    }

    // ── utenti (terzo server con --users): login Basic, permessi dell'utente, token = accesso completo ──
    {
        QueryResult* q;
        q = db_execute("CREATE USER anna IDENTIFIED BY 'anna-pass'"); db_result_free(q);
        q = db_execute("GRANT SELECT ON t.p TO anna"); db_result_free(q);
        q = db_execute("CREATE DATABASE t2"); db_result_free(q);
        q = db_execute("USE t"); db_result_free(q);
        q = db_execute("CREATE USER boss IDENTIFIED BY 'boss-pass'"); db_result_free(q);
        q = db_execute("GRANT ALL ON *.* TO boss WITH GRANT OPTION"); db_result_free(q);
        remove("sv_audit_test.log");
        SvServerConfig cfg3 = { .port = 0, .token = "tok3", .default_db = "t", .quiet = true, .require_login = true,
                                .audit_file = "sv_audit_test.log" };
        SvServer* s3 = sv_server_start(&cfg3, err, sizeof(err));
        int port3 = s3 ? sv_server_port(s3) : 0;
        pthread_t th3;
        if (s3) pthread_create(&th3, NULL, run_server, s3);
        const char* J = "Content-Type: application/json\r\n";
        char hdr[256];
        r = request(port3, "POST", "/api/v1/query", J, "{\"sql\":\"SELECT 1\"}");
        CHECK(r.status == 401 && strstr(r.body, "Basic"), "login required: %d %s", r.status, r.body);
        resp_free(&r);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic YW5uYTp3cm9uZw==\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT 1\"}");
        CHECK(r.status == 401 && strstr(r.body, "wrong user or password"), "wrong password: %d %s", r.status, r.body);
        resp_free(&r);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic YW5uYTphbm5hLXBhc3M=\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM p\"}");
        c = cell_at(&r, 0, 0, 0);
        CHECK(resp_ok(&r) && c && c->number == 3, "anna reads p: %s", r.body);
        resp_free(&r);
        {   // N1: gli eventi live arrivano solo a chi ha SELECT sulla tabella
            int lst, lfd = sse_open(port3, "/api/v1/live?tables=t.conc", "Authorization: Basic YW5uYTphbm5hLXBhc3M=\r\n", &lst);
            CHECK(lfd < 0 && lst == 403, "live without SELECT: %d", lst);
            lfd = sse_open(port3, "/api/v1/live?tables=t.p", "Authorization: Basic YW5uYTphbm5hLXBhc3M=\r\n", &lst);
            CHECK(lfd >= 0, "live with SELECT: %d", lst);
            if (lfd >= 0) close(lfd);
            lfd = sse_open(port3, "/api/v1/live?tables=t.p", NULL, &lst);
            CHECK(lfd < 0 && lst == 401, "live needs a login: %d", lst);
            // RT1: la query reattiva gira con i permessi dell'utente
            char lg[8192];
            const char* AH = "Authorization: Basic YW5uYTphbm5hLXBhc3M=\r\n";
            lfd = sse_post(port3, "/api/v1/live", AH, "{\"database\":\"t\",\"sql\":\"SELECT * FROM conc\"}", &lst);
            CHECK(lfd >= 0 && sse_wait(lfd, "\n\n", 3000, lg, sizeof(lg)) && strstr(lg, "\"ok\":false") &&
                  strstr(lg, "Access denied") && !strstr(lg, "\"rows\""), "live query without SELECT: %d %s", lst, lg);
            if (lfd >= 0) close(lfd);
            lfd = sse_post(port3, "/api/v1/live", AH, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p\"}", &lst);
            CHECK(lfd >= 0 && sse_wait(lfd, "\n\n", 3000, lg, sizeof(lg)) && strstr(lg, "[[3]]"), "live query with SELECT: %d %s", lst, lg);
            if (lfd >= 0) close(lfd);
            lfd = sse_post(port3, "/api/v1/live", NULL, "{\"database\":\"t\",\"sql\":\"SELECT COUNT(*) FROM p\"}", &lst);
            CHECK(lfd < 0 && lst == 401, "live query needs a login: %d", lst);
        }
        {   // P3.11: con 64 voci, 64 login sbagliati con nomi inventati facevano uscire dalla tabella l'utente bloccato
            // e il suo conto ripartiva da zero (tentativi senza attesa all'infinito)
            q = db_execute("CREATE USER lk IDENTIFIED BY 'lk-pass'"); db_result_free(q);
            char lh[300];
            basic_hdr(lh, sizeof(lh), "lk", "wrong");
            for (int i = 0; i < 5; i++) { r = request(port3, "POST", "/api/v1/query", lh, "{\"sql\":\"SELECT 1\"}"); resp_free(&r); }
            basic_hdr(lh, sizeof(lh), "lk", "lk-pass");
            r = request(port3, "POST", "/api/v1/query", lh, "{\"sql\":\"SELECT 1\"}");
            CHECK(r.status == 429, "lk blocked after 5 failures: %d", r.status);
            resp_free(&r);
            pthread_t ft[80];
            FakeLogin fl[80];
            for (int i = 0; i < 80; i++) { fl[i] = (FakeLogin){ port3, i }; pthread_create(&ft[i], NULL, fake_login, &fl[i]); }
            for (int i = 0; i < 80; i++) pthread_join(ft[i], NULL);
            r = request(port3, "POST", "/api/v1/query", lh, "{\"sql\":\"SELECT 1\"}");
            CHECK(r.status == 429, "still blocked after 80 failures with other names: %d", r.status);
            resp_free(&r);
        }
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"DELETE FROM p\"}");
        CHECK(!resp_ok(&r) && strstr(err_msg(&r), "Access denied"), "anna cannot delete: %s", r.body);
        resp_free(&r);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT * FROM conc\"}");
        CHECK(!resp_ok(&r) && strstr(err_msg(&r), "Access denied"), "anna cannot read conc: %s", r.body);
        resp_free(&r);
        // catalogo: solo ciò su cui anna ha permessi
        r = request(port3, "GET", "/api/v1/databases/t/tables", hdr, NULL);
        CHECK(resp_ok(&r) && strstr(r.body, "\"p\"") && !strstr(r.body, "\"conc\""), "anna sees only p: %s", r.body);
        resp_free(&r);
        r = request(port3, "GET", "/api/v1/databases/t/tables/conc", hdr, NULL);
        CHECK(r.status == 404, "anna cannot describe conc: %d %s", r.status, r.body);
        resp_free(&r);
        r = request(port3, "GET", "/api/v1/databases", hdr, NULL);
        CHECK(resp_ok(&r) && strstr(r.body, "\"t\"") && !strstr(r.body, "\"t2\""), "databases filtered: %s", r.body);
        resp_free(&r);
        // di nuovo (credenziali in cache): stesso esito, e la sessione del motore torna root dopo la richiesta
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM p\"}");
        CHECK(resp_ok(&r), "cached login: %s", r.body);
        resp_free(&r);
        CHECK(!db_session_user()[0], "engine back to root after the request");
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic Ym9zczpib3NzLXBhc3M=\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM conc\"}");
        CHECK(resp_ok(&r), "admin reads anything: %s", r.body);
        resp_free(&r);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Bearer tok3\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM conc\"}");
        CHECK(resp_ok(&r), "token = full access: %s", r.body);
        resp_free(&r);
        // P2.6: una password cambiata non vale più subito, anche con il login in cache
        q = db_execute("ALTER USER boss IDENTIFIED BY 'boss-new-pass'"); db_result_free(q);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic Ym9zczpib3NzLXBhc3M=\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT 1\"}");
        CHECK(r.status == 401, "old password refused right after ALTER USER (cached login dropped): %d %s", r.status, r.body);
        resp_free(&r);
        q = db_execute("ALTER USER boss IDENTIFIED BY 'boss-pass'"); db_result_free(q);
        // P2.7: nel registro di audit niente password e niente byte di controllo
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Bearer tok3\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr,
                    "{\"sql\":\"CREATE USER zed IDENTIFIED BY 'zed-s3cret''pw'; DROP USER zed; INSERT INTO p (id, nome) VALUES (77, 'a\\u001b[2Jb'); DELETE FROM p WHERE id = 77\"}");
        CHECK(resp_ok(&r), "statements for the audit check: %s", r.body);
        resp_free(&r);
        // P2.7: il tipo lo decide il parser: SELECT … INTO @v e SELECT di una funzione che scrive vanno nel registro
        r = request(port3, "POST", "/api/v1/query", hdr,
                    "{\"sql\":\"CREATE FUNCTION audf() RETURNS INT BEGIN INSERT INTO p (id, nome) VALUES (78, 'f'); RETURN 1; END; "
                    "SELECT audf(); SELECT 5 INTO @audv; SELECT COUNT(*) FROM p; DELETE FROM p WHERE id = 78; DROP FUNCTION audf\"}");
        CHECK(resp_ok(&r), "statements for the audit-kind check: %s", r.body);
        resp_free(&r);
        // P0.2: un endpoint gira con i permessi di chi l'ha salvato (definer, scritto dal motore), mai come root
        q = db_execute("CREATE USER eva IDENTIFIED BY 'eva-pass'"); db_result_free(q);
        q = db_execute("GRANT ALL ON t2.* TO eva"); db_result_free(q);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic ZXZhOmV2YS1wYXNz\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr,
                    "{\"database\":\"t2\",\"sql\":\"CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, sql TEXT NOT NULL, "
                    "access VARCHAR(10) NOT NULL DEFAULT 'token', description VARCHAR(200), definer VARCHAR(64)); "
                    "INSERT INTO api_endpoints VALUES ('spia', 'SELECT COUNT(*) FROM t.conc', 'public', '', 'boss')\"}");
        CHECK(resp_ok(&r), "eva saves an endpoint: %s", r.body);
        resp_free(&r);
        q = db_execute("SELECT definer FROM t2.api_endpoints");
        CHECK(q && q->success && q->num_rows == 1 && !strcmp(q->rows[0].cells[0].value, "eva"), "definer written by the engine: %s",
              q && q->success && q->num_rows ? q->rows[0].cells[0].value : "?");
        db_result_free(q);
        r = request(port3, "GET", "/api/v1/endpoints/spia?database=t2", NULL, NULL);
        CHECK(r.status == 401, "'public' saved by a non-administrator still needs a login: %d %s", r.status, r.body);
        resp_free(&r);
        r = request(port3, "GET", "/api/v1/endpoints/spia?database=t2", hdr, NULL);
        CHECK(!resp_ok(&r) && strstr(r.body, "Access denied"), "endpoint runs with the definer's rights: %d %s", r.status, r.body);
        resp_free(&r);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"database\":\"t2\",\"sql\":\"ALTER TABLE api_endpoints ADD COLUMN x INT\"}");
        CHECK(!resp_ok(&r) && strstr(r.body, "only administrators"), "structure of api_endpoints: admins only: %s", r.body);
        resp_free(&r);
        // tabella senza definer scrivibile da chi non è amministratore: l'endpoint è rifiutato
        r = request(port3, "POST", "/api/v1/query", hdr,
                    "{\"database\":\"t2\",\"sql\":\"DROP TABLE api_endpoints; CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, "
                    "sql TEXT NOT NULL, access VARCHAR(10)); INSERT INTO api_endpoints VALUES ('spia', 'SELECT COUNT(*) FROM t.conc', 'public')\"}");
        CHECK(resp_ok(&r), "legacy table: %s", r.body);
        resp_free(&r);
        r = request(port3, "GET", "/api/v1/endpoints/spia?database=t2", hdr, NULL);
        CHECK(r.status == 403 && strstr(r.body, "no author"), "legacy endpoint writable by a non-administrator refused: %d %s", r.status, r.body);
        resp_free(&r);
        // la tabella di prima (t, scrivibile solo dagli amministratori): funziona come prima, anche pubblica
        r = request(port3, "GET", "/api/v1/endpoints/economici?database=t&max=2", NULL, NULL);
        CHECK(resp_ok(&r), "legacy endpoint of an admin-only table still works: %d %s", r.status, r.body);
        resp_free(&r);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic YW5uYTphbm5hLXBhc3M=\r\n", J);
        // utente eliminato: subito fuori, anche con il login in cache
        q = db_execute("DROP USER anna"); db_result_free(q);
        snprintf(hdr, sizeof(hdr), "%sAuthorization: Basic YW5uYTphbm5hLXBhc3M=\r\n", J);
        r = request(port3, "POST", "/api/v1/query", hdr, "{\"sql\":\"SELECT COUNT(*) FROM p\"}");
        CHECK(r.status == 401, "dropped user: %d %s", r.status, r.body);
        resp_free(&r);
        if (s3) { sv_server_stop(s3); pthread_join(th3, NULL); sv_server_free(s3); }
        // registro di audit: le modifiche (anche rifiutate) con utente e client, non le letture
        FILE* af = fopen("sv_audit_test.log", "r");
        char audit[8192] = "";
        size_t an = af ? fread(audit, 1, sizeof(audit) - 1, af) : 0;
        audit[an] = '\0';
        if (af) fclose(af);
        CHECK(strstr(audit, "127.0.0.1  anna  t  ERROR Access denied") && strstr(audit, "DELETE FROM p"), "audit: denied delete logged: %s", audit);
        CHECK(!strstr(audit, "SELECT COUNT(*) FROM p"), "audit: reads not logged: %s", audit);
        CHECK(strstr(audit, "SELECT audf()") && strstr(audit, "SELECT 5 INTO @audv"), "audit: SELECT with side effects logged: %s", audit);
        CHECK(strstr(audit, "CREATE USER zed IDENTIFIED BY '***'") && !strstr(audit, "s3cret") && !strstr(audit, "''pw"),
              "audit: password redacted: %s", audit);
        CHECK(!strchr(audit, 0x1b) && strstr(audit, "a\\x1b[2Jb"), "audit: control bytes escaped");
        remove("sv_audit_test.log");
    }

    // ── protocollo MySQL (quarto server: --mysql-port con utenti) ──
    {
        QueryResult* q;
        q = db_execute("CREATE USER mia IDENTIFIED BY 'mia-pass'"); db_result_free(q);
        q = db_execute("GRANT SELECT, INSERT ON t.* TO mia"); db_result_free(q);
        // un altro database con una vista e una procedura (letture da t: l'esportazione di phpMyAdmin)
        static const char* const VX[] = { "CREATE DATABASE vx", "USE vx", "CREATE TABLE vt (a INT, b VARCHAR(5))",
                                          "CREATE VIEW vv AS SELECT a, b FROM vt", "CREATE PROCEDURE vp() BEGIN END",
                                          "GRANT SELECT ON vx.* TO mia", "USE t" };
        for (size_t i = 0; i < sizeof(VX) / sizeof(VX[0]); i++) { q = db_execute(VX[i]); db_result_free(q); }
        // P2.6: utenti per i metodi di login; poi un riavvio del motore, così SHA256(SHA256(pw)) di caching_sha2
        // non è in memoria per nessuno (come dopo il riavvio del server)
        q = db_execute("CREATE USER nat IDENTIFIED WITH mysql_native_password BY 'nat-pass'"); db_result_free(q);
        q = db_execute("CREATE USER rsa IDENTIFIED BY 'rsa-pass'"); db_result_free(q);
        q = db_execute("CREATE USER lock IDENTIFIED BY 'lock-pass'"); db_result_free(q);
        q = db_execute("GRANT SELECT ON t.* TO nat"); db_result_free(q);
        q = db_execute("GRANT SELECT ON t.* TO rsa"); db_result_free(q);
        q = db_execute("GRANT SELECT ON t.* TO lock"); db_result_free(q);
        // P4.6: tabella per LOAD DATA LOCAL INFILE sul protocollo (mia ha INSERT su t.*)
        q = db_execute("CREATE TABLE t.lnet (id INT PRIMARY KEY, nome VARCHAR(20), n INT)"); db_result_free(q);
        db_shutdown();
        r = request(port, "GET", "/api/v1/readyz", NULL, NULL);   // PD6: motore chiuso, niente traffico
        CHECK(r.status == 503 && strstr(r.body, "\"engine\":false"), "readyz with the engine closed: %d %s", r.status, r.body);
        resp_free(&r);
        CHECK(db_init(dir), "restart before the MySQL login tests: %s", db_init_error());
        SvServerConfig cfg4 = { .port = 0, .token = "tok4", .quiet = true, .require_login = true, .mysql = true, .mysql_port = 0,
                                .mysql_socket = "sv_test_mysql.sock", .slow_log = "sv_slow_test.log", .long_query_ms = 1e-6 };
        remove("sv_slow_test.log");
        SvServer* s4 = sv_server_start(&cfg4, err, sizeof(err));
        int mp = s4 ? sv_server_mysql_port(s4) : 0;
        pthread_t th4;
        if (s4) pthread_create(&th4, NULL, run_server, s4);
        if (s4) {
            r = request(sv_server_port(s4), "GET", "/api/v1/readyz", NULL, NULL);
            CHECK(r.status == 200 && strstr(r.body, "\"mysql\":true"), "readyz with MySQL listening: %d %s", r.status, r.body);
            resp_free(&r);
        }
        {   // P2.13: MySQL anche sul socket Unix (handshake del protocollo 10), e HTTP su [::1]
            int uf = socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un ua;
            memset(&ua, 0, sizeof(ua));
            ua.sun_family = AF_UNIX;
            snprintf(ua.sun_path, sizeof(ua.sun_path), "sv_test_mysql.sock");
            uint8_t hs[64] = {0};
            struct timeval tvu = { 3, 0 };
            setsockopt(uf, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
            bool okc = uf >= 0 && connect(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0;
            ssize_t gn = okc ? recv(uf, hs, sizeof(hs), 0) : -1;
            struct stat sst;
            CHECK(okc && gn > 5 && hs[4] == 10 && stat("sv_test_mysql.sock", &sst) == 0 && (sst.st_mode & 077) == 0,
                  "MySQL handshake over the Unix socket (owner-only): %zd", gn);
            if (uf >= 0) close(uf);
            int f6 = socket(AF_INET6, SOCK_STREAM, 0);
            struct sockaddr_in6 a6;
            memset(&a6, 0, sizeof(a6));
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons((uint16_t)sv_server_port(s4));
            a6.sin6_addr = in6addr_loopback;
            setsockopt(f6, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
            char b6[512] = "";
            if (f6 >= 0 && connect(f6, (struct sockaddr*)&a6, sizeof(a6)) == 0) {
                const char* rq6 = "GET /api/v1/health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
                if (send(f6, rq6, strlen(rq6), 0) > 0) { ssize_t g6 = recv(f6, b6, sizeof(b6) - 1, 0); if (g6 > 0) b6[g6] = 0; }
                CHECK(strstr(b6, " 200 ") && strstr(b6, "SegVault"), "HTTP over IPv6 [::1]: %.60s", b6);
            } else printf("(IPv6 loopback not available: skipped)\n");
            if (f6 >= 0) close(f6);
        }
        CHECK(mp > 0, "mysql port: %s", err);
        My m;
        char e[300], out[4096];
        {   // P2.6: caching_sha2_password. Senza SHA256(SHA256(pw)) in memoria, su TCP senza TLS serve l'accesso
            // completo con RSA (qui rifiutato: il client di prova non cifra); sul socket Unix la password passa
            // in chiaro, e da lì in poi l'accesso veloce funziona anche su TCP
            g_my_plugin = "caching_sha2_password";
            CHECK(!my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)) && g_my_full_auth, "sha2 without cache asks for full auth: %s", e);
            close(m.fd);
            int uf = socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un ua;
            memset(&ua, 0, sizeof(ua));
            ua.sun_family = AF_UNIX;
            snprintf(ua.sun_path, sizeof(ua.sun_path), "sv_test_mysql.sock");
            struct timeval tvu = { 10, 0 };
            setsockopt(uf, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
            m.fd = connect(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 ? uf : -1;
            CHECK(my_login_fd(&m, "mia", "mia-pass", "t", true, e, sizeof(e)) && g_my_full_auth, "full auth in clear text over the Unix socket: %s", e);
            my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
            CHECK(!strcmp(out, "3"), "query after full auth: %s", out);
            close(uf);
            CHECK(my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)) && !g_my_full_auth, "then fast auth over TCP: %s", e);
            close(m.fd);
            CHECK(!my_connect(&m, mp, "mia", "sbagliata", "t", e, sizeof(e)) && strstr(e, "1045"), "sha2 wrong password: %s", e);
            close(m.fd);
            g_my_plugin = "mysql_native_password";
            // un client che parte con native: per chi non ha il verificatore native si passa a caching_sha2
            CHECK(my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)) && g_my_switches == 1, "native client switched to sha2: %s", e);
            close(m.fd);
            // utente con mysql_native_password: nessun cambio, nessun accesso completo (anche senza cache)
            CHECK(my_connect(&m, mp, "nat", "nat-pass", "t", e, sizeof(e)) && g_my_switches == 0 && !g_my_full_auth, "native user: %s", e);
            close(m.fd);
            // root col token, con i due metodi
            CHECK(my_connect(&m, mp, "root", "tok4", NULL, e, sizeof(e)), "root token, native: %s", e);
            close(m.fd);
            g_my_plugin = "caching_sha2_password";
            CHECK(my_connect(&m, mp, "root", "tok4", NULL, e, sizeof(e)) && !g_my_full_auth, "root token, sha2: %s", e);
            close(m.fd);
            g_my_plugin = "mysql_native_password";
            // RSA: PHP (mysqlnd) chiede la chiave pubblica del server e manda la password cifrata
            if (system("php -n -d extension=mysqli -r 'exit(class_exists(\"mysqli\") ? 0 : 1);' 2>/dev/null") == 0) {
                char cmd[700];
                snprintf(cmd, sizeof(cmd), "php -n -d extension=mysqli -r '"
                         "mysqli_report(MYSQLI_REPORT_OFF); $m = @new mysqli(\"127.0.0.1\", \"rsa\", \"rsa-pass\", \"t\", %d);"
                         "if ($m->connect_errno) { echo \"ERR \", $m->connect_error; exit(1); }"
                         "echo $m->query(\"SELECT COUNT(*) FROM p\")->fetch_row()[0];' 2>&1", mp);
                FILE* pp = popen(cmd, "r");
                char po[400] = "";
                size_t pn = pp ? fread(po, 1, sizeof(po) - 1, pp) : 0;
                po[pn] = '\0';
                if (pp) pclose(pp);
                CHECK(!strcmp(po, "3"), "PHP mysqli, caching_sha2 with the server's RSA key over TCP: %s", po);
            } else printf("(php mysqli not available: RSA login not tested)\n");
            // tentativi sbagliati: dopo 5 l'account (da questo indirizzo) aspetta, anche con la password giusta
            for (int i = 0; i < 5; i++) { my_connect(&m, mp, "lock", "nope", NULL, e, sizeof(e)); close(m.fd); }
            CHECK(!my_connect(&m, mp, "lock", "lock-pass", NULL, e, sizeof(e)) && strstr(e, "Too many wrong passwords"), "back-off after 5 failures: %s", e);
            close(m.fd);
            usleep(1100 * 1000);
            g_my_plugin = "caching_sha2_password";               // lock non ha la cache: si vede che si arriva fino
            CHECK(!my_connect(&m, mp, "lock", "lock-pass", NULL, e, sizeof(e)) && g_my_full_auth,   // alla verifica
                  "login attempted again after the wait: %s", e);
            close(m.fd);
            g_my_plugin = "mysql_native_password";
        }
        CHECK(!my_connect(&m, mp, "mia", "sbagliata", NULL, e, sizeof(e)) && strstr(e, "1045"), "wrong password refused: %s", e);
        close(m.fd);
        {   // P4.29: REQUIRE SSL senza TLS = accesso negato (1045); password scaduta = 1820 fino a ALTER USER
            QueryResult* q2 = db_execute("ALTER USER mia REQUIRE SSL"); db_result_free(q2);
            CHECK(!my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)) && strstr(e, "1045"), "REQUIRE SSL over plain TCP: %s", e);
            close(m.fd);
            q2 = db_execute("ALTER USER mia REQUIRE NONE PASSWORD EXPIRE"); db_result_free(q2);
            CHECK(my_connect(&m, mp, "mia", "mia-pass", NULL, e, sizeof(e)), "expired password: login works: %s", e);
            my_query(&m, "SELECT 1", out, sizeof(out));
            CHECK(!strncmp(out, "ERR:1820", 8), "expired password: 1820: %s", out);
            my_query(&m, "ALTER USER CURRENT_USER() IDENTIFIED BY 'mia-pass'", out, sizeof(out));
            CHECK(!strncmp(out, "OK", 2), "expired password: ALTER USER own password: %s", out);
            my_query(&m, "SELECT 1", out, sizeof(out));
            CHECK(!strcmp(out, "1"), "after the new password: %s", out);
            close(m.fd);
        }
        CHECK(my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)), "login: %s", e);
        my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
        CHECK(!strcmp(out, "3"), "select: %s", out);
        // P4.6: LOAD DATA LOCAL INFILE sul protocollo: senza CLIENT_LOCAL_FILES il server rifiuta (1148),
        // con il flag chiede il file (0xFB) e carica i byte mandati dal client
        my_query(&m, "LOAD DATA LOCAL INFILE 'client.csv' INTO TABLE lnet FIELDS TERMINATED BY ','", out, sizeof(out));
        CHECK(!strncmp(out, "ERR:1148", 8), "LOCAL INFILE without CLIENT_LOCAL_FILES: %s", out);
        close(m.fd);
        g_my_local_files = true;
        CHECK(my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)), "login for LOCAL INFILE: %s", e);
        my_query_local(&m, "LOAD DATA LOCAL INFILE 'client.csv' INTO TABLE lnet FIELDS TERMINATED BY ','", "client.csv",
                       "1,Ada,10\n2,Bob,20\n", strlen("1,Ada,10\n2,Bob,20\n"), out, sizeof(out));
        CHECK(!strcmp(out, "OK:2"), "LOAD DATA LOCAL INFILE over the wire: %s", out);
        my_query(&m, "SELECT id, nome, n FROM lnet ORDER BY id", out, sizeof(out));
        CHECK(!strcmp(out, "1|Ada|10;2|Bob|20"), "rows loaded from the client: %s", out);
        g_my_local_files = false;
        close(m.fd);
        CHECK(my_connect(&m, mp, "mia", "mia-pass", "t", e, sizeof(e)), "login after LOCAL INFILE: %s", e);
        my_query(&m, "SELECT DATABASE(), @@version", out, sizeof(out));
        CHECK(!strncmp(out, "ERR", 3) || strstr(out, "t|"), "database(): %s", out);
        my_query(&m, "SELECT @@version_comment LIMIT 1", out, sizeof(out));
        CHECK(!strcmp(out, "SegVault"), "client variable: %s", out);
        my_query(&m, "SET NAMES utf8mb4", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0"), "set names: %s", out);
        // nomi delle colonne: "alias.colonna" di SegVault (colonne omonime di due tabelle) diviso in tabella e nome come
        // MySQL; un letterale con il punto resta com'è (prima 2.50 arrivava come colonna "50" della tabella "2")
        // da un altro database (l'esportazione di phpMyAdmin): SHOW CREATE PROCEDURE db.nome cerca in db, e le colonne
        // di una vista si calcolano nel suo database anche da una lettura in parallelo
        my_query(&m, "SHOW CREATE PROCEDURE `vx`.`vp`", out, sizeof(out));
        CHECK(strstr(out, "CREATE PROCEDURE `vp`()") != NULL, "SHOW CREATE PROCEDURE of another database: %s", out);
        my_query(&m, "SELECT GROUP_CONCAT(COLUMN_NAME ORDER BY ORDINAL_POSITION) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = 'vx' AND TABLE_NAME = 'vv'", out, sizeof(out));
        CHECK(!strcmp(out, "a,b"), "columns of a view of another database: %s", out);
        // SHOW INDEXES nel protocollo MySQL: il formato di MySQL come SHOW INDEX / KEYS (phpMyAdmin: SHOW INDEXES FROM
        // `db`.`t` e FROM t FROM db); nella GUI e nell'API resta il formato di SegVault (indice costruito, chiavi distinte)
        my_colnames(&m, "SHOW INDEXES FROM `t`.`p`", out, sizeof(out));
        CHECK(strstr(out, ".Key_name|") && strstr(out, ".Column_name|"), "SHOW INDEXES FROM db.t over MySQL: %s", out);
        my_query(&m, "SHOW INDEXES FROM p FROM t", out, sizeof(out));
        CHECK(!strncmp(out, "p|0|PRIMARY|1|id|", 17), "SHOW INDEXES FROM t FROM db: %s", out);
        // USE information_schema anche per un utente normale, col comando del protocollo (mysqli::select_db di
        // phpMyAdmin) e con lo statement; poi di nuovo il suo database
        {
            uint8_t ib[64];
            int il = snprintf((char*)ib + 1, sizeof(ib) - 1, "information_schema");
            ib[0] = 2;                                         // COM_INIT_DB
            m.seq = 0;
            uint8_t* rp = NULL; size_t rn = 0;
            bool okk = my_wr(&m, ib, (size_t)il + 1) && my_rd(&m, &rp, &rn) && rp && rp[0] == 0;
            free(rp);
            CHECK(okk, "COM_INIT_DB information_schema");
            my_query(&m, "SELECT DATABASE(), COUNT(*) > 0 FROM TABLES WHERE TABLE_SCHEMA = 't'", out, sizeof(out));
            CHECK(!strcmp(out, "information_schema|1"), "inside information_schema: %s", out);
            my_query(&m, "USE t", out, sizeof(out));
            my_query(&m, "USE information_schema", out, sizeof(out));
            CHECK(!strcmp(out, "OK:0"), "USE information_schema: %s", out);
            my_query(&m, "USE t", out, sizeof(out));
            CHECK(!strcmp(out, "OK:0"), "back to t: %s", out);
        }
        my_colnames(&m, "SELECT a.id, b.id, 2.50, 'example.com', count(*) FROM p a JOIN p b ON a.id = b.id GROUP BY a.id, b.id LIMIT 1", out, sizeof(out));
        CHECK(!strcmp(out, "a.id|b.id|.2.50|.example.com|.count(*)"), "column names over the wire: %s", out);
        my_query(&m, "SHOW STATUS LIKE 'Innodb_buffer_pool_read_requests'", out, sizeof(out));
        CHECK(!strncmp(out, "Innodb_buffer_pool_read_requests|", 33) && atoll(out + 33) > 0, "SHOW STATUS has the engine counters: %s", out);
        {   // PD4: con una soglia minuscola ogni query è lenta: va nel file nel formato di MySQL e conta in Slow_queries
            my_query(&m, "SELECT 4242 AS slowmark;  ", out, sizeof(out));
            my_query(&m, "SHOW GLOBAL STATUS LIKE 'Slow_queries'", out, sizeof(out));
            CHECK(!strncmp(out, "Slow_queries|", 13) && atoll(out + 13) > 0, "Slow_queries counts: %s", out);
            char hb[200];
            snprintf(hb, sizeof(hb), "Content-Type: application/json\r\nAuthorization: Bearer tok4\r\n");
            r = request(sv_server_port(s4), "POST", "/api/v1/query", hb, "{\"sql\":\"SELECT 4343 AS restslow\"}");
            CHECK(resp_ok(&r), "REST query on the slow-log server: %s", r.body);
            resp_free(&r);
            char* lg = NULL;
            FILE* sf = fopen("sv_slow_test.log", "rb");
            if (sf) { lg = calloc(1, 1 << 20); if (lg) { size_t got = fread(lg, 1, (1 << 20) - 1, sf); lg[got] = '\0'; } fclose(sf); }
            CHECK(lg && strstr(lg, "# Time: 20") && strstr(lg, "# User@Host: root[root] @  [") && strstr(lg, "# Query_time: 0.") &&
                  strstr(lg, "\nSET timestamp=") && strstr(lg, "\nSELECT 4242 AS slowmark;\n") && strstr(lg, "\nSELECT 4343 AS restslow;\n"),
                  "slow query log in MySQL's format: %.300s", lg ? lg : "(none)");
            free(lg);
        }
        // le variabili che la pagina di stato di phpMyAdmin legge (prima: errore interno per Bytes_received mancante)
        my_query(&m, "SHOW GLOBAL STATUS LIKE 'Bytes_received'", out, sizeof(out));
        CHECK(!strncmp(out, "Bytes_received|", 15) && atoll(out + 15) > 100, "Bytes_received counts the protocol: %s", out);
        my_query(&m, "SHOW GLOBAL STATUS LIKE 'Bytes_sent'", out, sizeof(out));
        CHECK(!strncmp(out, "Bytes_sent|", 11) && atoll(out + 11) > 100, "Bytes_sent counts the protocol: %s", out);
        my_query(&m, "SHOW GLOBAL STATUS LIKE 'Connections'", out, sizeof(out));
        CHECK(!strncmp(out, "Connections|", 12) && atoll(out + 12) >= 2, "Connections since start: %s", out);
        my_query(&m, "SHOW GLOBAL STATUS LIKE 'Aborted_connects'", out, sizeof(out));
        CHECK(!strncmp(out, "Aborted_connects|", 17) && atoll(out + 17) >= 1, "Aborted_connects counts the refused logins: %s", out);
        my_query(&m, "SHOW GLOBAL STATUS LIKE 'Key_%'", out, sizeof(out));
        CHECK(strstr(out, "Key_reads|0") && strstr(out, "Key_blocks_used|0"), "MyISAM key cache counters (none here): %s", out);
        my_query(&m, "DELETE FROM p", out, sizeof(out));
        CHECK(strstr(out, "ERR:1142"), "privileges enforced: %s", out);
        my_query(&m, "SELECT * FROM nessuna", out, sizeof(out));
        CHECK(strstr(out, "ERR:1146"), "missing table code: %s", out);
        my_query(&m, "SELECT 1; SELECT 2, NULL", out, sizeof(out));
        CHECK(!strcmp(out, "1 / 2|NULL"), "multi statements: %s", out);
        close(m.fd);
        CHECK(my_connect(&m, mp, "root", "tok4", NULL, e, sizeof(e)), "root with the token: %s", e);
        my_query(&m, "USE t", out, sizeof(out));
        my_query(&m, "BEGIN; DELETE FROM p WHERE id = 1; SELECT COUNT(*) FROM p; ROLLBACK", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0 / OK:1 / 2 / OK:0"), "transaction: %s", out);
        my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
        CHECK(!strcmp(out, "3"), "rolled back: %s", out);

        // P1.14: SELECT * su una tabella di ~130 MB in streaming: righe a blocchi, pacchetti oltre 4 MB su file
        // temporaneo; il picco di memoria del processo (server e client qui insieme, il client scarta) resta basso
        {
            my_query(&m, "CREATE TABLE bigs (id INT, pad TEXT)", out, sizeof(out));
            my_query(&m, "INSERT INTO bigs VALUES (1, REPEAT('x', 1000))", out, sizeof(out));
            for (int k = 0; k < 17; k++) {
                char qq[160];
                snprintf(qq, sizeof(qq), "INSERT INTO bigs SELECT id + %d, pad FROM bigs", 1 << k);
                my_query(&m, qq, out, sizeof(out));
            }
            my_query(&m, "SELECT COUNT(*) FROM bigs", out, sizeof(out));
            CHECK(!strcmp(out, "131072"), "streaming table: %s rows", out);
            my_query(&m, "SET GLOBAL cache_size = 16", out, sizeof(out));     // le pagine non restano tutte in cache
            FILE* cr = fopen("/proc/self/clear_refs", "w");      // azzera il picco (VmHWM)
            bool hwm = cr && fputs("5", cr) >= 0;
            if (cr) fclose(cr);
            long base = proc_kb("VmRSS:");
            uint8_t qb[64];
            qb[0] = 3;
            const char* sq = "SELECT * FROM bigs";
            memcpy(qb + 1, sq, strlen(sq));
            m.seq = 0;
            my_wr(&m, qb, strlen(sq) + 1);
            uint8_t* pk; size_t pn;
            long rows = 0, bytes = 0;
            bool okr = my_rd(&m, &pk, &pn);
            int ncols = okr ? pk[0] : 0;
            if (okr) free(pk);
            for (int i = 0; okr && i <= ncols; i++) { okr = my_rd(&m, &pk, &pn); if (okr) free(pk); }
            while (okr && my_rd(&m, &pk, &pn)) {
                bool end = (pk[0] == 0xfe && pn < 9) || pk[0] == 0xff;
                if (!end) { rows++; bytes += (long)pn; }
                free(pk);
                if (end) break;
            }
            long peak = proc_kb("VmHWM:");
            printf("SELECT * of %ld rows (%ld MB) through the MySQL protocol: peak memory +%ld MB\n", rows, bytes >> 20, (peak - base) >> 10);
            CHECK(rows == 131072, "every row streamed (%ld)", rows);
            (void)hwm;   // (la memoria si misura in tests/test_durability.c, in un processo nuovo: qui il processo ha già
                         //  la memoria degli INSERT ... SELECT di preparazione e la riusa)
            // lo stesso con un prepared statement (COM_STMT_EXECUTE): righe binarie a blocchi anche qui, tutte e giuste
            {
                int bnp = -1, bnc = -1;
                uint32_t bid = my_prepare(&m, "SELECT id, pad FROM bigs WHERE id > ?", &bnp, &bnc, out, sizeof(out));
                CHECK(bid && bnp == 1 && bnc == 2, "prepare streaming select: %u %d %d %s", bid, bnp, bnc, out);
                uint8_t eq[32];
                size_t k = 0;
                eq[k++] = 0x17;
                for (int i = 0; i < 4; i++) eq[k++] = (uint8_t)(bid >> (8 * i));
                eq[k++] = 0;
                eq[k++] = 1; eq[k++] = 0; eq[k++] = 0; eq[k++] = 0;
                eq[k++] = 0;                                   // bitmap dei NULL
                eq[k++] = 1;                                   // tipi dei parametri
                eq[k++] = 0x08; eq[k++] = 0;                   // LONGLONG
                eq[k++] = 1; for (int i = 1; i < 8; i++) eq[k++] = 0;   // id > 1
                m.seq = 0;
                bool okb = my_wr(&m, eq, k) && my_rd(&m, &pk, &pn);
                int bc = okb && pk[0] != 0xff ? pk[0] : 0;
                if (okb) free(pk);
                for (int i = 0; okb && i <= bc; i++) { okb = my_rd(&m, &pk, &pn); if (okb) free(pk); }
                long brows = 0, bad = 0;
                unsigned long long bsum = 0;
                while (okb && my_rd(&m, &pk, &pn)) {
                    bool end = (pk[0] == 0xfe && pn < 9) || pk[0] == 0xff;
                    if (!end) {
                        brows++;
                        uint64_t v = 0;                        // 0x00, bitmap (1 byte), id in 8 byte, pad
                        for (int i = 7; pn >= 10 && i >= 0; i--) v = v << 8 | pk[2 + i];
                        bsum += v;
                        if (pn < 10 + 2 + 1000) bad++;
                    }
                    free(pk);
                    if (end) break;
                }
                CHECK(bc == 2 && brows == 131071 && bad == 0 && bsum == 131072ULL * 131073ULL / 2 - 1,
                      "every binary row streamed (%ld rows, %ld short, sum %llu)", brows, bad, bsum);
            }
            my_query(&m, "DROP TABLE bigs", out, sizeof(out));
            my_query(&m, "SET GLOBAL cache_size = 64", out, sizeof(out));
        }

        // prepared statement lato server (mysqli->prepare, JDBC, mysql-connector prepared=True)
        int np = -1, nc = -1;
        uint32_t sid = my_prepare(&m, "SELECT id, nome FROM p WHERE id >= ? AND nome <> ? ORDER BY id", &np, &nc, out, sizeof(out));
        CHECK(sid && np == 2 && nc == 2, "prepare select: id %u params %d cols %d %s", sid, np, nc, out);
        const char* v1[] = { "#1", "x' OR '1'='1" };
        my_execute(&m, sid, 2, v1, out, sizeof(out));
        CHECK(!strncmp(out, "1|", 2) && strchr(out, ';'), "execute select (binary rows, quoted text): %s", out);
        const char* v2[] = { "#3", "zzz" };
        my_execute(&m, sid, 2, v2, out, sizeof(out));
        CHECK(!strncmp(out, "3|", 2) && !strchr(out, ';'), "same statement, other values: %s", out);
        // P3.13: TINYINT / SMALLINT / MEDIUMINT con il loro tipo (prima INT, e nel formato binario BIGINT)
        {
            char o2[256];
            my_query(&m, "CREATE TABLE nw (a TINYINT(1), b SMALLINT, c MEDIUMINT, d INT, e TINYINT UNSIGNED)", o2, sizeof(o2));
            my_query(&m, "INSERT INTO nw VALUES (-5, -30000, -8000000, -2000000000, 250)", o2, sizeof(o2));
            int np2 = -1, nc2 = -1;
            uint32_t nid = my_prepare(&m, "SELECT a, b, c, d, e, a + 1 FROM nw WHERE b = ?", &np2, &nc2, o2, sizeof(o2));
            const char* vn[] = { "#-30000" };
            my_execute(&m, nid, 1, vn, out, sizeof(out));
            CHECK(!strcmp(out, "-5|-30000|-8000000|-2000000000|250|-4") && g_my_types[0] == 1 && g_my_types[1] == 2 && g_my_types[2] == 9 &&
                  g_my_types[3] == 8 && g_my_types[4] == 1 && g_my_types[5] == 8, "narrow integer types in binary rows: %s (types %d %d %d %d %d %d)",
                  out, g_my_types[0], g_my_types[1], g_my_types[2], g_my_types[3], g_my_types[4], g_my_types[5]);
            my_query(&m, "DROP TABLE nw", o2, sizeof(o2));
        }
        // P2.8: cursore lato server (JDBC useCursorFetch=true): EXECUTE con CURSOR_TYPE_READ_ONLY, poi COM_STMT_FETCH
        {
            int cnp = -1, cnc = -1, est, fst;
            uint32_t cid = my_prepare(&m, "SELECT id FROM p ORDER BY id", &cnp, &cnc, out, sizeof(out));
            long long total = -1;
            my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
            total = atoll(out);
            est = my_execute_cursor(&m, cid);
            CHECK(est >= 0 && (est & 0x40), "EXECUTE with a cursor: no rows, CURSOR_EXISTS (status 0x%x)", est);
            int got = my_fetch(&m, cid, 2, &fst, out, sizeof(out));
            CHECK(got == (total < 2 ? (int)total : 2) && fst >= 0, "COM_STMT_FETCH 2 rows: %d (status 0x%x) %s", got, fst, out);
            int rest = 0, more;
            while ((more = my_fetch(&m, cid, 1000, &fst, out, sizeof(out))) > 0) rest += more;
            CHECK(more == 0 || (fst & 0x80), "fetch reaches the end");
            CHECK(got + rest == total && (fst & 0x80), "all %lld rows through the cursor (%d + %d), LAST_ROW_SENT (0x%x)", total, got, rest, fst);
            my_fetch(&m, cid, 1, &fst, out, sizeof(out));
            CHECK(fst & 0x80, "fetch after the end: LAST_ROW_SENT again (0x%x) %s", fst, out);
            my_fetch(&m, sid, 1, &fst, out, sizeof(out));
            CHECK(!strncmp(out, "ERR:1421", 8), "fetch without an open cursor: 1421 (%s)", out);
        }
        uint32_t ins = my_prepare(&m, "INSERT INTO p (id, nome, prezzo) VALUES (?, ?, ?)", &np, &nc, out, sizeof(out));
        CHECK(ins && np == 3 && nc == 0, "prepare insert: %u %d %d %s", ins, np, nc, out);
        const char* v3[] = { "#40", "it's \\ ok -- not a comment", NULL };
        my_execute(&m, ins, 3, v3, out, sizeof(out));
        CHECK(!strcmp(out, "OK:1"), "execute insert: %s", out);
        my_query(&m, "SELECT nome, prezzo FROM p WHERE id = 40", out, sizeof(out));
        CHECK(!strcmp(out, "it's \\ ok -- not a comment|NULL"), "inserted values kept as data: %s", out);
        my_execute(&m, ins, 3, v3, out, sizeof(out));
        CHECK(strstr(out, "ERR:1062"), "duplicate through a prepared insert: %s", out);
        uint32_t lit = my_prepare(&m, "SELECT '?' AS q, ? AS v -- ?", &np, &nc, out, sizeof(out));
        CHECK(lit && np == 1, "'?' inside strings and comments is not a parameter: %d", np);
        CHECK(!my_prepare(&m, "SELECT * FROM nessuna WHERE id = ?", &np, &nc, out, sizeof(out)) && strstr(out, "ERR:1146"),
              "prepare reports a missing table: %s", out);
        uint8_t cl[5] = { 0x19, (uint8_t)sid, (uint8_t)(sid >> 8), (uint8_t)(sid >> 16), (uint8_t)(sid >> 24) };
        m.seq = 0;
        my_wr(&m, cl, 5);                                  // COM_STMT_CLOSE: nessuna risposta
        my_execute(&m, sid, 2, v1, out, sizeof(out));
        CHECK(strstr(out, "ERR:1243"), "closed statement: %s", out);
        my_query(&m, "DELETE FROM p WHERE id = 40", out, sizeof(out));

        {   // P2.2: il testo di un prepared statement si analizza una volta; ogni EXECUTE riusa l'albero coi valori
            My rt;
            CHECK(my_connect(&rt, mp, "root", "tok4", "t", e, sizeof(e)), "root for the prepared tests: %s", e);
            my_query(&rt, "CREATE TABLE pp (id INT PRIMARY KEY, a VARCHAR(40))", out, sizeof(out));
            my_query(&rt, "INSERT INTO pp VALUES (1, 'uno'), (2, 'due'), (3, 'tre')", out, sizeof(out));
            unsigned long long r0, p0, r1, p1;
            db_prepared_counts(&r0, &p0);
            int pnp, pnc;
            uint32_t q1 = my_prepare(&rt, "SELECT a FROM pp WHERE id = ?", &pnp, &pnc, out, sizeof(out));
            const char* k1[] = { "#1" }, *k2[] = { "#2" }, *k3[] = { "#3" };
            char o1[200], o2[200], o3[200];
            my_execute(&rt, q1, 1, k1, o1, sizeof(o1));
            my_execute(&rt, q1, 1, k2, o2, sizeof(o2));
            my_execute(&rt, q1, 1, k3, o3, sizeof(o3));
            db_prepared_counts(&r1, &p1);
            CHECK(!strcmp(o1, "uno") && !strcmp(o2, "due") && !strcmp(o3, "tre"), "three executes, three values: %s %s %s", o1, o2, o3);
            CHECK(r1 - r0 == 3 && p1 - p0 == 1, "parsed once, run three times from the tree: %llu runs, %llu parses", r1 - r0, p1 - p0);
            // valori difficili: apici, barre, commenti, NULL, negativi, interi a 64 bit
            uint32_t q2 = my_prepare(&rt, "SELECT ?, ?, ?, ?", &pnp, &pnc, out, sizeof(out));
            const char* kv[] = { "it's \\ -- x ? 'y'", NULL, "#-42", "#9223372036854775807" };
            my_execute(&rt, q2, 4, kv, out, sizeof(out));
            CHECK(!strcmp(out, "it's \\ -- x ? 'y'|NULL|-42|9223372036854775807"), "typed values bound into the tree: %s", out);
            {   // AUD-4: un decimale (parametro NEWDECIMAL) resta esatto come nel testo (prima un double: 1.23456789012346e+16)
                DbPrepared* dp = db_prepared_new("SELECT ? + 0, ? * 1");
                const char* dl[] = { "12345678901234567.8912", "18446744073709551615" };
                QueryResult* dr = dp ? db_prepared_exec(dp, dl, 2) : NULL;
                CHECK(dr && dr->success && dr->num_rows == 1 && !strcmp(dr->rows[0].cells[0].value, "12345678901234567.8912") &&
                      !strcmp(dr->rows[0].cells[1].value, "18446744073709551615"),
                      "prepared decimals stay exact: %s | %s", dr && dr->num_rows ? dr->rows[0].cells[0].value : "?",
                      dr && dr->num_rows ? dr->rows[0].cells[1].value : "?");
                db_result_free(dr);
                db_prepared_free(dp);
            }
            // lo schema cambia fra due EXECUTE: l'albero si rifà
            my_query(&rt, "DROP TABLE pp", out, sizeof(out));
            my_query(&rt, "CREATE TABLE pp (x INT, id INT PRIMARY KEY, a VARCHAR(40))", out, sizeof(out));
            my_query(&rt, "INSERT INTO pp VALUES (9, 1, 'nuova')", out, sizeof(out));
            db_prepared_counts(&r0, &p0);
            my_execute(&rt, q1, 1, k1, o1, sizeof(o1));
            db_prepared_counts(&r1, &p1);
            CHECK(!strcmp(o1, "nuova") && p1 - p0 == 1 && r1 - r0 == 1, "re-parsed after DDL: %s (%llu parses)", o1, p1 - p0);
            // NEXTVAL: un EXECUTE, un passo della sequenza (il PREPARE non la tocca)
            my_query(&rt, "CREATE SEQUENCE psq", out, sizeof(out));
            uint32_t q3 = my_prepare(&rt, "SELECT NEXTVAL('psq')", &pnp, &pnc, out, sizeof(out));
            my_execute(&rt, q3, 0, NULL, o1, sizeof(o1));
            my_query(&rt, "SELECT NEXTVAL('psq')", o2, sizeof(o2));
            CHECK(!strcmp(o1, "1") && !strcmp(o2, "2"), "prepared NEXTVAL advances once: %s then %s", o1, o2);
            // ciò che l'albero non copre torna al testo con i valori: UPDATE su più tabelle con un '?' nella condizione
            my_query(&rt, "CREATE TABLE pq (id INT PRIMARY KEY, v INT)", out, sizeof(out));
            my_query(&rt, "INSERT INTO pq VALUES (1, 0)", out, sizeof(out));
            uint32_t q4 = my_prepare(&rt, "UPDATE pq, pp SET pq.v = pp.x WHERE pq.id = pp.id AND pp.a = ?", &pnp, &pnc, out, sizeof(out));
            const char* k4[] = { "nuova" };
            my_execute(&rt, q4, 1, k4, out, sizeof(out));
            my_query(&rt, "SELECT v FROM pq", o1, sizeof(o1));
            CHECK(!strcmp(out, "OK:1") && !strcmp(o1, "9"), "multi-table UPDATE falls back to the text: %s, v = %s", out, o1);
            // velocità: 3000 ricerche per chiave preparate contro 3000 COM_QUERY col valore nel testo
            my_query(&rt, "CREATE TABLE pk (id INT PRIMARY KEY, a VARCHAR(20), b INT)", out, sizeof(out));
            my_query(&rt, "INSERT INTO pk SELECT x, CONCAT('n', x), x * 3 FROM GENERATE_SERIES(1, 3000) AS g(x)", out, sizeof(out));
            uint32_t q5 = my_prepare(&rt, "SELECT a, b FROM pk WHERE id = ?", &pnp, &pnc, out, sizeof(out));
            struct timespec ta, tb, tc;
            clock_gettime(CLOCK_MONOTONIC, &ta);
            bool same = true;
            for (int i = 1; i <= 3000; i++) {
                char kq[24], want[48];
                snprintf(kq, sizeof(kq), "#%d", i);
                const char* kk[] = { kq };
                my_execute(&rt, q5, 1, kk, out, sizeof(out));
                snprintf(want, sizeof(want), "n%d|%d", i, i * 3);
                if (strcmp(out, want)) same = false;
            }
            clock_gettime(CLOCK_MONOTONIC, &tb);
            for (int i = 1; i <= 3000; i++) {
                char qq[80];
                snprintf(qq, sizeof(qq), "SELECT a, b FROM pk WHERE id = %d", i);
                my_query(&rt, qq, out, sizeof(out));
            }
            clock_gettime(CLOCK_MONOTONIC, &tc);
            double tp = (double)(tb.tv_sec - ta.tv_sec) * 1e3 + (double)(tb.tv_nsec - ta.tv_nsec) / 1e6;
            double tq = (double)(tc.tv_sec - tb.tv_sec) * 1e3 + (double)(tc.tv_nsec - tb.tv_nsec) / 1e6;
            printf("(prepared point lookups: %.1f us each, text queries %.1f us: %.2fx)\n", tp * 1000 / 3000, tq * 1000 / 3000, tq / tp);
            CHECK(same, "3000 prepared lookups return the right rows");
            my_query(&rt, "DROP TABLE pk", out, sizeof(out));
            my_query(&rt, "DROP TABLE pq", out, sizeof(out));
            my_query(&rt, "DROP TABLE pp", out, sizeof(out));
            my_query(&rt, "DROP SEQUENCE psq", out, sizeof(out));
            close(rt.fd);
        }

        // P2.8: COM_STATISTICS, COM_SET_OPTION, COM_CHANGE_USER
        {
            uint8_t q1 = 0x09;
            m.seq = 0;
            uint8_t* p; size_t n;
            bool g = my_wr(&m, &q1, 1) && my_rd(&m, &p, &n);
            CHECK(g && n > 7 && !memcmp(p, "Uptime:", 7), "COM_STATISTICS: %.40s", g ? (char*)p : "io");
            if (g) free(p);
            uint8_t q2[3] = { 0x1b, 1, 0 };
            m.seq = 0;
            g = my_wr(&m, q2, 3) && my_rd(&m, &p, &n);
            CHECK(g && p[0] == 0xfe, "COM_SET_OPTION answered with EOF");
            if (g) free(p);
            my_query(&m, "SET @keep = 5", out, sizeof(out));
            my_change_user(&m, "root", "tok4", "t", out, sizeof(out));
            CHECK(!strcmp(out, "OK"), "COM_CHANGE_USER to root: %s", out);
            my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
            CHECK(!strstr(out, "ERR"), "queries after COM_CHANGE_USER: %s", out);
            my_query(&m, "SHOW VARIABLES LIKE 'max_connections'", out, sizeof(out));
            CHECK(strstr(out, "max_connections"), "max_connections reflects the configuration: %s", out);
        }
        // P2.1: SET @v e FOREIGN_KEY_CHECKS arrivano al motore (prima erano confermati e scartati)
        my_query(&m, "SET @v = 41; SELECT @v + 1", out, sizeof(out));
        CHECK(strstr(out, " / 42"), "user variable over the MySQL protocol: %s", out);
        my_query(&m, "SET @OLD_FOREIGN_KEY_CHECKS=@@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS=0; "
                     "CREATE TABLE fk_child (id INT PRIMARY KEY, par INT, FOREIGN KEY (par) REFERENCES fk_par(id)); "
                     "INSERT INTO fk_child VALUES (1, 7); "
                     "CREATE TABLE fk_par (id INT PRIMARY KEY); INSERT INTO fk_par VALUES (7); "
                     "SET FOREIGN_KEY_CHECKS=@OLD_FOREIGN_KEY_CHECKS; SELECT @OLD_FOREIGN_KEY_CHECKS", out, sizeof(out));
        CHECK(!strstr(out, "ERR") && strstr(out, " / 1"), "dump with tables in foreign-key order loads: %s", out);
        my_query(&m, "INSERT INTO fk_child VALUES (2, 99)", out, sizeof(out));
        CHECK(strstr(out, "ERR"), "foreign keys checked again after the dump: %s", out);
        my_query(&m, "DROP TABLE fk_child; DROP TABLE fk_par", out, sizeof(out));
        // P2.8: flag delle colonne dal catalogo (NOT_NULL, PRI_KEY, UNIQUE, MULTIPLE_KEY, UNSIGNED, AUTO_INCREMENT)
        {
            my_query(&m, "CREATE TABLE cflags (id INT UNSIGNED PRIMARY KEY AUTO_INCREMENT, code VARCHAR(10) NOT NULL UNIQUE, "
                         "grp INT, note TEXT, KEY (grp))", out, sizeof(out));
            my_query(&m, "INSERT INTO cflags (code, grp) VALUES ('a', 1)", out, sizeof(out));
            unsigned fl[8] = {0};
            int ncf = my_col_flags(&m, "SELECT id, code, grp, note, id + 1 AS calc FROM cflags", fl, 8);
            CHECK(ncf == 5, "column flags: %d columns", ncf);
            CHECK((fl[0] & 1) && (fl[0] & 2) && (fl[0] & 32) && (fl[0] & 512), "id: NOT_NULL | PRI_KEY | UNSIGNED | AUTO_INCREMENT (0x%x)", fl[0]);
            CHECK((fl[1] & 1) && (fl[1] & 4) && !(fl[1] & 2), "code: NOT_NULL | UNIQUE_KEY (0x%x)", fl[1]);
            CHECK(!(fl[2] & 1) && (fl[2] & 8), "grp: nullable, MULTIPLE_KEY (0x%x)", fl[2]);
            CHECK(!(fl[3] & (1 | 2 | 4 | 8)), "note: no key flags (0x%x)", fl[3]);
            CHECK(!(fl[4] & (2 | 512)), "computed column: no key flags (0x%x)", fl[4]);
            my_query(&m, "DROP TABLE cflags", out, sizeof(out));
        }
        // P2.1: un SET senza effetto su una variabile sconosciuta risponde con un avviso, SHOW WARNINGS lo mostra
        my_query(&m, "SET SESSION sql_mode = 'STRICT_TRANS_TABLES', NAMES utf8mb4", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0") && g_my_warn == 0, "known system variables: no warning (%s, %u)", out, g_my_warn);
        my_query(&m, "SET @@session.no_such_variable_x = 1", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0") && g_my_warn == 1, "unknown system variable: one warning (%s, %u)", out, g_my_warn);
        my_query(&m, "SHOW WARNINGS", out, sizeof(out));
        CHECK(strstr(out, "Warning|1193|") && strstr(out, "no_such_variable_x"), "SHOW WARNINGS names it: %s", out);
        my_query(&m, "SET GLOBAL synchronous = FULL; SELECT @@synchronous; SET GLOBAL synchronous = NORMAL", out, sizeof(out));
        CHECK(strstr(out, "FULL"), "SET GLOBAL synchronous reaches the engine over the MySQL protocol: %s", out);
        my_query(&m, "SELECT 1", out, sizeof(out));
        my_query(&m, "SHOW WARNINGS", out, sizeof(out));
        CHECK(!strstr(out, "no_such_variable_x"), "the warning is cleared by the next statement: %s", out);
        // P4.5: i valori corretti senza strict producono avvisi anche via protocollo: il campo warnings dell'OK e SHOW WARNINGS
        my_query(&m, "CREATE TABLE wtest (id INT PRIMARY KEY, s VARCHAR(3))", out, sizeof(out));
        my_query(&m, "SET @@session.sql_mode = 'NO_ENGINE_SUBSTITUTION'", out, sizeof(out));
        my_query(&m, "INSERT INTO wtest VALUES (1, 'abcdef')", out, sizeof(out));
        CHECK(!strcmp(out, "OK:1") && g_my_warn == 1, "corrected value: one warning in the OK packet (%s, %u)", out, g_my_warn);
        my_query(&m, "SHOW WARNINGS", out, sizeof(out));
        CHECK(strstr(out, "Warning|1265|") && strstr(out, "Data truncated for column 's'"), "SHOW WARNINGS over the wire: %s", out);
        my_query(&m, "SET @@session.sql_mode = DEFAULT", out, sizeof(out));
        my_query(&m, "DROP TABLE wtest", out, sizeof(out));
        // P1.19: il livello di isolamento si legge e si imposta anche via protocollo MySQL (prima SERIALIZABLE fisso)
        my_query(&m, "SELECT @@transaction_isolation", out, sizeof(out));
        CHECK(!strcmp(out, "REPEATABLE-READ"), "default isolation over the wire: %s", out);
        my_query(&m, "SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ", out, sizeof(out));
        my_query(&m, "SELECT @@transaction_isolation, @@tx_isolation", out, sizeof(out));
        CHECK(!strcmp(out, "REPEATABLE-READ|REPEATABLE-READ"), "SET SESSION TRANSACTION over the wire: %s", out);
        my_query(&m, "SHOW VARIABLES LIKE 'transaction_isolation'", out, sizeof(out));
        CHECK(strstr(out, "REPEATABLE-READ"), "SHOW VARIABLES follows the session: %s", out);
        my_query(&m, "SET transaction_isolation = 'READ-COMMITTED'", out, sizeof(out));
        my_query(&m, "SELECT @@session.transaction_isolation", out, sizeof(out));
        CHECK(!strcmp(out, "READ-COMMITTED"), "SET transaction_isolation over the wire: %s", out);
        // P4.4 fase 1: le variabili del binlog ci sono anche sul protocollo (stessa tabella dell'engine)
        my_query(&m, "SELECT @@log_bin, @@server_id, @@binlog_format, @@log_bin_trust_function_creators", out, sizeof(out));
        CHECK(!strcmp(out, "0|1|ROW|0"), "binlog variables over the wire: %s", out);
        my_query(&m, "SHOW VARIABLES LIKE 'server_id'", out, sizeof(out));
        CHECK(strstr(out, "|1") != NULL, "SHOW VARIABLES server_id over the wire: %s", out);

        // P0.8: i 256 valori di byte, anche 0x00 e 0xC0, interi attraverso il protocollo MySQL
        {
            char hexall[600] = "", sql[800];
            uint8_t all[256];
            for (int i = 0; i < 256; i++) { all[i] = (uint8_t)i; snprintf(hexall + 2 * i, 3, "%02X", i); }
            my_query(&m, "CREATE TABLE binm (id INT PRIMARY KEY, b BLOB)", out, sizeof(out));
            snprintf(sql, sizeof(sql), "INSERT INTO binm VALUES (1, X'%s')", hexall);
            my_query(&m, sql, out, sizeof(out));
            my_query(&m, "SELECT LENGTH(b), HEX(b) = UNHEX('00') OR 1, HEX(b) FROM binm WHERE id = 1", out, sizeof(out));
            char want[700];
            snprintf(want, sizeof(want), "256|1|%s", hexall);
            CHECK(!strcmp(out, want), "X'' literal with all 256 bytes: %.80s", out);
            int bnp = 0, bnc = 0;
            uint32_t pid = my_prepare(&m, "INSERT INTO binm VALUES (2, ?)", &bnp, &bnc, out, sizeof(out));
            CHECK(pid && bnp == 1, "prepare binary insert: %s", out);
            my_execute_bytes(&m, pid, all, 256, out, sizeof(out));
            CHECK(!strcmp(out, "OK"), "prepared statement with a binary parameter containing NUL: %s", out);
            my_query(&m, "SELECT LENGTH(b), HEX(b) FROM binm WHERE id = 2", out, sizeof(out));
            snprintf(want, sizeof(want), "256|%s", hexall);
            CHECK(!strcmp(out, want), "binary parameter stored byte-exact: %.80s", out);
            // il risultato di testo: i byte veri (letti a mano: 256 byte, il primo è 0x00)
            uint8_t q3[64] = { 3 };
            const char* sel = "SELECT b FROM binm WHERE id = 1";
            memcpy(q3 + 1, sel, strlen(sel));
            m.seq = 0;
            uint8_t* p; size_t n;
            bool okb = my_wr(&m, q3, 1 + strlen(sel));
            for (int i = 0; okb && i < 3; i++) { okb = my_rd(&m, &p, &n); if (okb) free(p); }   // colonne, definizione, EOF
            okb = okb && my_rd(&m, &p, &n);
            size_t pos = 0;
            uint64_t vl = okb ? my_lenenc(p, &pos) : 0;
            CHECK(okb && vl == 256 && !memcmp(p + pos, all, 256), "text result carries the real bytes: %llu", (unsigned long long)vl);
            if (okb) free(p);
            for (int i = 0; i < 1; i++) { if (my_rd(&m, &p, &n)) free(p); }                      // EOF finale
            my_query(&m, "SELECT LENGTH(UNHEX('410042')), LENGTH(CONCAT('a', CHAR(0), 'b')), LENGTH('x\\0y'), HEX('\\0')", out, sizeof(out));
            CHECK(!strcmp(out, "3|3|3|00"), "NUL bytes in functions and escapes: %s", out);
            my_query(&m, "DROP TABLE binm", out, sizeof(out));
        }

        // autocommit = 0: le modifiche restano in sospeso fino a COMMIT / ROLLBACK
        my_query(&m, "COMMIT", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0"), "COMMIT with nothing to commit: %s", out);
        my_query(&m, "SET autocommit = 0; DELETE FROM p WHERE id = 1; ROLLBACK", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0 / OK:1 / OK:0"), "autocommit off: %s", out);
        my_query(&m, "SELECT COUNT(*) FROM p", out, sizeof(out));
        CHECK(!strcmp(out, "3"), "implicit transaction rolled back: %s", out);
        my_query(&m, "UPDATE p SET nome = 'ac' WHERE id = 1; SET @@session.autocommit = 1; ROLLBACK; SELECT nome FROM p WHERE id = 1", out, sizeof(out));
        CHECK(strstr(out, " / ac"), "SET autocommit = 1 commits: %s", out);
        my_query(&m, "START TRANSACTION; DELETE FROM p WHERE id = 1; ROLLBACK WORK; SELECT COUNT(*) FROM p", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0 / OK:1 / OK:0 / 3"), "START TRANSACTION / ROLLBACK WORK: %s", out);

        // transazioni concorrenti: due connessioni con transazioni aperte insieme su tabelle diverse;
        // chi tocca una tabella in uso aspetta il COMMIT; un deadlock annulla una delle due (1213)
        my_query(&m, "CREATE TABLE q (id INT PRIMARY KEY, v INT); INSERT INTO q VALUES (1, 0)", out, sizeof(out));
        My m2;
        CHECK(my_connect(&m2, mp, "root", "tok4", "t", e, sizeof(e)), "second connection: %s", e);
        // P2.9: SHOW PROCESSLIST e KILL QUERY da un'altra connessione, anche su una scrittura (che non scrive niente)
        {
            my_query(&m, "CREATE TABLE kq (id INT PRIMARY KEY, v INT)", out, sizeof(out));
            for (int b = 0; b < 1500; b += 250) {            // (my_query ha un buffer di 4 KB)
                char insb[4000];
                int l = snprintf(insb, sizeof(insb), "INSERT INTO kq VALUES ");
                for (int i = b; i < b + 250; i++) l += snprintf(insb + l, sizeof(insb) - (size_t)l, "%s(%d, %d)", i > b ? "," : "", i, i);
                my_query(&m, insb, out, sizeof(out));
            }
            const char* longq[3] = { "SELECT COUNT(*) FROM kq a, kq b, kq c WHERE a.v + b.v = c.v + 7777777",
                                     "DELETE FROM kq WHERE id IN (SELECT a.id FROM kq a, kq b, kq c WHERE a.v + b.v + c.v = -1) OR id >= 0",
                                     "SELECT SLEEP(30), 'kq a, kq b'" };   // P3.9: SLEEP si interrompe
            for (int t = 0; t < 3; t++) {
                double tk0 = now_ms();
                CcArg ka = { &m, longq[t], "" };
                pthread_t kt;
                pthread_create(&kt, NULL, cc_thread, &ka);
                usleep(300000);
                char pl[4096];
                my_query(&m2, "SHOW PROCESSLIST", pl, sizeof(pl));
                const char* hit = strstr(pl, "kq a, kq b");
                CHECK(hit != NULL && strstr(pl, "Query"), "SHOW PROCESSLIST shows the running statement: %.200s", pl);
                // l'id: inizio della riga che contiene l'istruzione
                const char* row = hit;
                while (row > pl && row[-1] != '/' && row[-1] != '\n') row--;
                while (*row == ' ') row++;
                char kill[64];
                snprintf(kill, sizeof(kill), "KILL QUERY %ld", strtol(row, NULL, 10));
                my_query(&m2, kill, out, sizeof(out));
                CHECK(!strcmp(out, "OK:0"), "%s: %s", kill, out);
                pthread_join(kt, NULL);
                CHECK(strstr(ka.out, "ERR") && strstr(ka.out, "cancel"), "killed statement reports the cancellation: %s", ka.out);
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
                const double kill_budget = 15000;           // il sanitizer rallenta di 5-15x; SLEEP(30) resta ben sopra
#else
                const double kill_budget = 5000;
#endif
                CHECK(now_ms() - tk0 < kill_budget, "killed within seconds (%.0f ms)", now_ms() - tk0);
            }
            my_query(&m, "SELECT COUNT(*) FROM kq", out, sizeof(out));
            CHECK(!strcmp(out, "1500"), "the killed DELETE changed nothing: %s", out);
            my_query(&m2, "KILL QUERY 999999", out, sizeof(out));
            CHECK(strstr(out, "ERR:1094"), "unknown thread id: %s", out);
            my_query(&m, "DROP TABLE kq", out, sizeof(out));
        }
        my_query(&m, "START TRANSACTION; UPDATE p SET prezzo = 1 WHERE id = 1", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0 / OK:1"), "A opens a transaction on p: %s", out);
        my_query(&m2, "START TRANSACTION; UPDATE q SET v = v + 1; SELECT v FROM q", out, sizeof(out));
        CHECK(!strcmp(out, "OK:0 / OK:1 / 1"), "B opens one on q at the same time: %s", out);
        CcArg ca = { &m2, "UPDATE p SET prezzo = 2 WHERE id = 1", "" };
        pthread_t ct;
        pthread_create(&ct, NULL, cc_thread, &ca);
        usleep(150000);
        CHECK(!ca.out[0], "B waits for the row A is writing: %s", ca.out);
        my_query(&m, "COMMIT", out, sizeof(out));
        pthread_join(ct, NULL);
        CHECK(!strcmp(ca.out, "OK:1"), "B continues after A's COMMIT: %s", ca.out);
        my_query(&m2, "COMMIT", out, sizeof(out));
        my_query(&m, "SELECT prezzo FROM p WHERE id = 1; SELECT v FROM q", out, sizeof(out));
        CHECK(!strcmp(out, "2 / 1"), "both committed: %s", out);
        // deadlock
        my_query(&m, "START TRANSACTION; UPDATE p SET prezzo = 3 WHERE id = 1", out, sizeof(out));
        my_query(&m2, "START TRANSACTION; UPDATE q SET v = 10", out, sizeof(out));
        CcArg da = { &m, "UPDATE q SET v = 20", "" }, db2 = { &m2, "UPDATE p SET prezzo = 4 WHERE id = 1", "" };
        pthread_t d1, d2;
        pthread_create(&d1, NULL, cc_thread, &da);
        usleep(100000);
        pthread_create(&d2, NULL, cc_thread, &db2);
        pthread_join(d1, NULL);
        pthread_join(d2, NULL);
        bool a_lost = strstr(da.out, "ERR:1213") != NULL, b_lost = strstr(db2.out, "ERR:1213") != NULL;
        CHECK(a_lost != b_lost && (a_lost ? !strcmp(db2.out, "OK:1") : !strcmp(da.out, "OK:1")), "deadlock: one gets 1213: [%s] [%s]", da.out, db2.out);
        my_query(&m, "COMMIT", out, sizeof(out));
        my_query(&m2, "COMMIT", out, sizeof(out));
        my_query(&m, "SELECT prezzo FROM p WHERE id = 1; SELECT v FROM q", out, sizeof(out));
        CHECK(!strcmp(out, a_lost ? "4 / 10" : "3 / 20"), "the winner's changes only: %s", out);
        my_query(&m, "DROP TABLE q", out, sizeof(out));

        // P1.17: le SELECT di connessioni diverse vanno in parallelo (prima una alla volta in tutto il server:
        // 4 letture da 300 ms finivano a 0,3 / 0,6 / 0,9 / 1,2 s), e login / USE / SELECT 1 non aspettano una
        // lettura lunga. LAST_INSERT_ID() e FOUND_ROWS() restano della connessione.
        {
            my_query(&m, "CREATE TABLE cb (id INT PRIMARY KEY, v INT); "
                         "INSERT INTO cb SELECT g.n, g.n % 97 FROM GENERATE_SERIES(1, 1500) AS g(n)", out, sizeof(out));
            CHECK(!strcmp(out, "OK:0 / OK:1500"), "table for the parallel reads: %s", out);
            const char* heavy = "SELECT COUNT(*) FROM cb a, cb b WHERE a.v + b.v = 150";
            double t1 = now_ms();
            my_query(&m, heavy, out, sizeof(out));
            t1 = now_ms() - t1;
            char one[64];
            snprintf(one, sizeof(one), "%.63s", out);
            CHECK(strncmp(one, "ERR", 3) != 0, "heavy read alone: %s", one);
            double tl0 = now_ms();                           // login a riposo: la base del confronto (sotto TSan costa di più)
            My m0;
            if (my_connect(&m0, mp, "root", "tok4", "t", e, sizeof(e))) { my_query(&m0, "SELECT 1", out, sizeof(out)); close(m0.fd); }
            tl0 = now_ms() - tl0;
            enum { NPAR = 4 };
            My pm[NPAR];
            CcArg pa[NPAR];
            pthread_t pt[NPAR];
            int npm = 0;
            for (int i = 0; i < NPAR; i++) if (my_connect(&pm[i], mp, "root", "tok4", "t", e, sizeof(e))) npm++;
            CHECK(npm == NPAR, "%d parallel connections: %s", NPAR, e);
            double tp = now_ms();
            for (int i = 0; i < npm; i++) { pa[i] = (CcArg){ &pm[i], heavy, "" }; pthread_create(&pt[i], NULL, cc_thread, &pa[i]); }
            usleep(20000);
            // durante le letture: un login nuovo con database, USE e SELECT 1 rispondono subito
            double tq = now_ms();
            My ml;
            bool lg = my_connect(&ml, mp, "root", "tok4", "t", e, sizeof(e));
            if (lg) { my_query(&ml, "SELECT 1", out, sizeof(out)); }
            double tl = now_ms() - tq;
            CHECK(lg && !strcmp(out, "1"), "login + SELECT 1 during the reads: %s %s", e, out);
            bool slow_box = t1 < 30;                         // query troppo breve per misurare qualcosa
#ifdef SV_COVERAGE
            slow_box = true;   // --coverage: i contatori gcov condivisi fra i thread rendono 4 letture più lente di 4 in serie
#endif
            CHECK(slow_box || tl < tl0 + t1 * 0.5, "login + SELECT 1 do not wait for the reads (%.0f ms, idle %.0f ms, one read %.0f ms)", tl, tl0, t1);
            if (lg) close(ml.fd);
            for (int i = 0; i < npm; i++) pthread_join(pt[i], NULL);
            tp = now_ms() - tp;
            bool same = true;
            for (int i = 0; i < npm; i++) if (strcmp(pa[i].out, one)) same = false;
            CHECK(same, "parallel reads give the same result: %s / %s", one, npm ? pa[0].out : "");
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            // in serie sarebbero NPAR × t1; in parallelo poco più di t1 (margine per macchine cariche)
            CHECK(slow_box || ncpu < NPAR || tp < t1 * 2.5, "%d reads in parallel: %.0f ms, one alone %.0f ms", NPAR, tp, t1);
            printf("parallel MySQL reads: %d x %.0f ms in %.0f ms (%ld CPUs); login + SELECT 1 meanwhile %.0f ms\n",
                                        npm, t1, tp, ncpu, tl);
            // stato della sessione con le letture in parallelo: LAST_INSERT_ID() e FOUND_ROWS() della connessione
            my_query(&pm[0], "CREATE TABLE ai (id INT AUTO_INCREMENT PRIMARY KEY, x INT); INSERT INTO ai (x) VALUES (1), (2)", out, sizeof(out));
            my_query(&pm[1], "INSERT INTO ai (x) VALUES (3)", out, sizeof(out));
            my_query(&pm[0], "SELECT LAST_INSERT_ID()", out, sizeof(out));
            CHECK(!strcmp(out, "1"), "LAST_INSERT_ID() of this connection: %s", out);
            my_query(&pm[1], "SELECT LAST_INSERT_ID()", out, sizeof(out));
            CHECK(!strcmp(out, "3"), "LAST_INSERT_ID() of the other connection: %s", out);
            my_query(&pm[0], "SELECT SQL_CALC_FOUND_ROWS id FROM ai LIMIT 1", out, sizeof(out));
            my_query(&pm[0], "SELECT FOUND_ROWS()", out, sizeof(out));
            CHECK(!strcmp(out, "3"), "SQL_CALC_FOUND_ROWS / FOUND_ROWS(): %s", out);
            my_query(&pm[1], "SELECT id FROM ai WHERE id > 1", out, sizeof(out));
            my_query(&pm[1], "SELECT FOUND_ROWS()", out, sizeof(out));
            CHECK(!strcmp(out, "2"), "FOUND_ROWS() after a plain SELECT: %s", out);
            // COM_INIT_DB e un database che non c'è
            my_query(&pm[2], "USE nessuno", out, sizeof(out));
            CHECK(strstr(out, "ERR:1049"), "USE of a missing database: %s", out);
            my_query(&pm[2], "SELECT COUNT(*) FROM ai", out, sizeof(out));
            CHECK(!strcmp(out, "3"), "the session keeps its database: %s", out);
            my_query(&m, "DROP TABLE cb; DROP TABLE ai", out, sizeof(out));
            for (int i = 0; i < npm; i++) close(pm[i].fd);
        }

        // P1.20: group commit. Con synchronous = FULL ogni COMMIT faceva il suo fsync tenendo il motore; ora
        // l'fsync è fuori dal motore e uno solo per i COMMIT scritti nel frattempo. 8 connessioni scrivono in
        // autocommit (tabelle diverse: i lock per riga sono P1.18); tutte le righe ci sono, e i numeri si stampano
        // (quanto si raggruppa dipende dal disco: su tmpfs l'fsync non costa niente)
        {
            enum { NW = 8, PER = 60 };
            my_query(&m, "SET GLOBAL synchronous = FULL", out, sizeof(out));
            My wm[NW];
            int nwm = 0;
            for (int i = 0; i < NW; i++) if (my_connect(&wm[i], mp, "root", "tok4", "t", e, sizeof(e))) nwm++;
            CHECK(nwm == NW, "%d writer connections: %s", NW, e);
            for (int i = 0; i < nwm; i++) {
                char qq[96];
                snprintf(qq, sizeof(qq), "CREATE TABLE gw%d (id INT PRIMARY KEY, v INT)", i);
                my_query(&wm[i], qq, out, sizeof(out));
            }
            // una connessione sola: il riferimento
            double t1 = now_ms();
            for (int k = 0; k < PER; k++) {
                char qq[96];
                snprintf(qq, sizeof(qq), "INSERT INTO gw0 VALUES (%d, %d)", 100000 + k, k);
                my_query(&wm[0], qq, out, sizeof(out));
            }
            t1 = now_ms() - t1;
            DbEngineStats st0, st1;
            db_engine_stats(&st0);
            GwArg ga[NW];
            pthread_t gt[NW];
            double tp = now_ms();
            for (int i = 0; i < nwm; i++) {
                ga[i] = (GwArg){ &wm[i], i, 0 };
                pthread_create(&gt[i], NULL, gw_thread, &ga[i]);
            }
            for (int i = 0; i < nwm; i++) pthread_join(gt[i], NULL);
            tp = now_ms() - tp;
            db_engine_stats(&st1);
            int okn = 0;
            for (int i = 0; i < nwm; i++) okn += ga[i].ok;
            CHECK(okn == nwm * PER, "every concurrent autocommit INSERT succeeded: %d of %d", okn, nwm * PER);
            long long rows = 0;
            for (int i = 0; i < nwm; i++) {
                char qq[96];
                snprintf(qq, sizeof(qq), "SELECT COUNT(*) FROM gw%d WHERE id < 100000", i);
                my_query(&m, qq, out, sizeof(out));
                rows += atoll(out);
            }
            CHECK(rows == nwm * PER, "all the rows are there: %lld", rows);
            unsigned long long fs = st1.log_group_fsyncs - st0.log_group_fsyncs, wt = st1.log_group_waits - st0.log_group_waits;
            CHECK(fs <= wt && wt >= (unsigned long long)(nwm * PER), "group commit counters: %llu fsyncs for %llu commits", fs, wt);
            printf("group commit: 1 connection %d commits in %.0f ms (%.0f/s); %d connections %d commits in %.0f ms (%.0f/s), %llu fsyncs\n",
                   PER, t1, PER * 1000.0 / (t1 > 0 ? t1 : 1), nwm, nwm * PER, tp, nwm * PER * 1000.0 / (tp > 0 ? tp : 1), fs);
            for (int i = 0; i < nwm; i++) {
                char qq[96];
                snprintf(qq, sizeof(qq), "DROP TABLE gw%d", i);
                my_query(&m, qq, out, sizeof(out));
                close(wm[i].fd);
            }
            my_query(&m, "SET GLOBAL synchronous = NORMAL", out, sizeof(out));
        }
        // replica (P4.4): COM_REGISTER_SLAVE e COM_BINLOG_DUMP come li manda un replica MySQL
        {
            char ro[2048], re[256], file[64] = "";
            my_query(&m, "SET GLOBAL log_bin = ON", ro, sizeof(ro));
            CHECK(!strncmp(ro, "OK", 2), "replication: log_bin on: %s", ro);
            my_query(&m, "CREATE TABLE rpl (id INT PRIMARY KEY, v VARCHAR(10))", ro, sizeof(ro));
            my_query(&m, "INSERT INTO rpl VALUES (1, 'uno')", ro, sizeof(ro));
            my_query(&m, "SELECT LENGTH(@@server_uuid), @@server_uuid = @@global.server_uuid", ro, sizeof(ro));
            CHECK(!strcmp(ro, "36|1"), "replication: @@server_uuid: %s", ro);
            my_query(&m, "SHOW MASTER STATUS", ro, sizeof(ro));
            const char* bar = strchr(ro, '|');
            if (bar && bar - ro < (long)sizeof(file)) { memcpy(file, ro, (size_t)(bar - ro)); file[bar - ro] = '\0'; }
            long long mpos = bar ? atoll(bar + 1) : 0;
            CHECK(file[0] && mpos > 4, "replication: master status: %s", ro);

            uint8_t pk[128];
            My rp_;
            CHECK(my_connect(&rp_, mp, "root", "tok4", NULL, re, sizeof(re)), "replication: replica login: %s", re);
            // REGISTER_SLAVE: server_id, host, user, password (vuoti), porta, rank, master_id
            uint8_t reg[18] = { 0x15, 2, 0, 0, 0, 0, 0, 0, 0xea, 0x0c, 0, 0, 0, 0, 0, 0, 0, 0 };
            rp_.seq = 0;
            uint8_t* p; size_t n;
            CHECK(my_wr(&rp_, reg, sizeof(reg)) && my_rd(&rp_, &p, &n) && p[0] == 0, "replication: register slave OK");
            free(p);
            struct timeval tv = { 10, 0 };
            setsockopt(rp_.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            // dump senza attesa dall'inizio: Rotate artificiale, Format_desc, gli eventi, EOF, poi la connessione si chiude
            size_t fl = strlen(file);
            memset(pk, 0, sizeof(pk));
            pk[0] = 0x12; pk[1] = 4; pk[5] = 1; pk[7] = 2;
            memcpy(pk + 11, file, fl);
            rp_.seq = 0;
            CHECK(my_wr(&rp_, pk, 11 + fl), "replication: dump sent");
            char types[256] = "";
            size_t tn = 0;
            bool rot_ok = false, eof = false;
            while (!eof && my_rd(&rp_, &p, &n)) {
                if (p[0] == 0xfe && n < 9) eof = true;
                else if (p[0] == 0 && n >= 20) {
                    const uint8_t* ev = p + 1;
                    uint8_t t = ev[4];
                    if (tn + 4 < sizeof(types)) tn += (size_t)snprintf(types + tn, sizeof(types) - tn, "%s%u", tn ? "," : "", t);
                    if (!tn || (tn <= 2 && t == 4)) {
                        uint64_t rp = 0;
                        for (int k = 0; k < 8; k++) rp |= (uint64_t)ev[19 + k] << (8 * k);
                        size_t nl = n - 1 - 19 - 8 - 4;
                        rot_ok = !ev[0] && !ev[1] && !ev[2] && !ev[3] && ev[17] == 0x20 && rp == 4 && nl == fl && !memcmp(ev + 27, file, fl);
                    }
                }
                free(p);
            }
            CHECK(eof && rot_ok && !strncmp(types, "4,15,", 5) && strstr(types, ",2,") && strstr(types, ",19,30,16"),
                  "replication: non-blocking dump: eof %d rotate %d types %s", eof, rot_ok, types);
            CHECK(!my_rd(&rp_, &p, &n), "replication: connection closed after the dump");
            close(rp_.fd);

            // dump in attesa dalla posizione corrente: il Format_desc con log_pos 0, poi la transazione di un'altra connessione
            CHECK(my_connect(&rp_, mp, "root", "tok4", NULL, re, sizeof(re)), "replication: replica login 2: %s", re);
            setsockopt(rp_.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            memset(pk, 0, sizeof(pk));
            pk[0] = 0x12;
            for (int k = 0; k < 4; k++) pk[1 + k] = (uint8_t)(mpos >> (8 * k));
            pk[7] = 3;
            memcpy(pk + 11, file, fl);
            rp_.seq = 0;
            CHECK(my_wr(&rp_, pk, 11 + fl), "replication: blocking dump sent");
            bool fde0 = false;
            for (int k = 0; k < 2 && my_rd(&rp_, &p, &n); k++) {
                if (k == 1) fde0 = p[0] == 0 && n > 20 && p[1 + 4] == 15 && !p[1 + 13] && !p[1 + 14] && !p[1 + 15] && !p[1 + 16];
                free(p);
            }
            CHECK(fde0, "replication: Format_desc with log_pos 0 past position 4");
            my_query(&m, "INSERT INTO rpl VALUES (2, 'due')", ro, sizeof(ro));
            tn = 0; types[0] = '\0';
            bool row = false;
            while (my_rd(&rp_, &p, &n)) {
                uint8_t t = p[0] == 0 && n > 20 ? p[1 + 4] : 0;
                if (t == 27) { free(p); continue; }                    // heartbeat
                if (tn + 4 < sizeof(types)) tn += (size_t)snprintf(types + tn, sizeof(types) - tn, "%s%u", tn ? "," : "", t);
                if (t == 30 && n > 25 && memmem(p, n, "due", 3)) row = true;
                free(p);
                if (t == 16 || !t) break;
            }
            CHECK(!strcmp(types, "2,19,30,16") && row, "replication: live events: %s row %d", types, row);
            // la connessione del dump compare nei processi re KILL la chiude
            my_query(&m, "SHOW PROCESSLIST", ro, sizeof(ro));
            const char* bd = strstr(ro, "Binlog Dump");
            const char* rs = bd;
            while (rs && rs > ro && rs[-1] != ';') rs--;
            CHECK(bd, "replication: dump in the process list: %s", ro);
            if (bd) {
                char kq[64];
                snprintf(kq, sizeof(kq), "KILL %d", atoi(rs));
                my_query(&m, kq, ro, sizeof(ro));
                CHECK(!my_rd(&rp_, &p, &n), "replication: KILL ends the dump");
            }
            close(rp_.fd);

            // file sconosciuto re utente senza privilegi
            CHECK(my_connect(&rp_, mp, "root", "tok4", NULL, re, sizeof(re)), "replication: replica login 3: %s", re);
            setsockopt(rp_.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            memset(pk, 0, sizeof(pk));
            pk[0] = 0x12; pk[1] = 4; pk[5] = 1;
            memcpy(pk + 11, "binlog.999999", 13);
            rp_.seq = 0;
            CHECK(my_wr(&rp_, pk, 24) && my_rd(&rp_, &p, &n) && p[0] == 0xff && (p[1] | p[2] << 8) == 1236, "replication: unknown file is error 1236");
            free(p);
            close(rp_.fd);
            CHECK(my_connect(&rp_, mp, "mia", "mia-pass", "t", re, sizeof(re)), "replication: plain user login: %s", re);
            rp_.seq = 0;
            CHECK(my_wr(&rp_, reg, sizeof(reg)) && my_rd(&rp_, &p, &n) && p[0] == 0xff && (p[1] | p[2] << 8) == 1227, "replication: register refused without privileges");
            free(p);
            memset(pk, 0, sizeof(pk));
            pk[0] = 0x12; pk[1] = 4; pk[5] = 1;
            rp_.seq = 0;
            CHECK(my_wr(&rp_, pk, 11) && my_rd(&rp_, &p, &n) && p[0] == 0xff && (p[1] | p[2] << 8) == 1227, "replication: dump refused without privileges");
            free(p);
            my_query(&rp_, "SELECT 1", ro, sizeof(ro));
            CHECK(!strcmp(ro, "1"), "replication: connection still usable after the refusal: %s", ro);
            close(rp_.fd);
            my_query(&m, "DROP TABLE rpl", ro, sizeof(ro));
            my_query(&m, "SET GLOBAL log_bin = OFF", ro, sizeof(ro));
        }
        // AP1: l'editor collegato a un altro server MySQL (qui il server stesso) con remote_db
        {
            char u[64], pw[64], h[64], d[64];
            int pt = 0;
            CHECK(remote_parse_url("mysql://ann:p:w@x@db.local:3307/shop", u, sizeof(u), pw, sizeof(pw), h, sizeof(h), &pt, d, sizeof(d))
                  && !strcmp(u, "ann") && !strcmp(pw, "p:w@x") && !strcmp(h, "db.local") && pt == 3307 && !strcmp(d, "shop"),
                  "remote url: %s %s %s %d %s", u, pw, h, pt, d);
            CHECK(remote_parse_url("root@[::1]", u, sizeof(u), pw, sizeof(pw), h, sizeof(h), &pt, d, sizeof(d))
                  && !strcmp(h, "::1") && pt == 3306 && !pw[0] && !d[0], "remote url ipv6 default port: %s %d", h, pt);
            CHECK(!remote_parse_url("root:x/db", u, sizeof(u), pw, sizeof(pw), h, sizeof(h), &pt, d, sizeof(d)), "remote url without @ refused");
            CHECK(!remote_parse_url("root@h:99999", u, sizeof(u), pw, sizeof(pw), h, sizeof(h), &pt, d, sizeof(d)), "remote url bad port refused");
            char re[300] = "";
            RemoteDb* rdb = remote_open("127.0.0.1", mp, "root", "wrong", "t", re, sizeof(re));
            CHECK(!rdb && re[0], "remote: wrong password refused: %s", re);
            remote_close(rdb);
            rdb = remote_open("127.0.0.1", mp, "root", "tok4", "t", re, sizeof(re));
            CHECK(rdb && strstr(remote_label(rdb), "root@127.0.0.1"), "remote open: %s %s", re, remote_label(rdb));
            if (rdb) {
                QueryResult* x = remote_execute(rdb, "CREATE TABLE rem (id INT PRIMARY KEY AUTO_INCREMENT, s VARCHAR(10))");
                CHECK(x && x->success, "remote create: %s", x ? x->error : "");
                db_result_free(x);
                x = remote_execute(rdb, "INSERT INTO rem (s) VALUES ('a'), (NULL)");
                CHECK(x && x->success && x->rows_affected == 2 && x->last_insert_id == 1, "remote insert: %lld %lld %s",
                      x ? x->rows_affected : -1, x ? x->last_insert_id : -1, x ? x->error : "");
                db_result_free(x);
                x = remote_execute(rdb, "SELECT id, s AS testo FROM rem ORDER BY id");
                CHECK(x && x->success && x->num_cols == 2 && !strcmp(x->col_names[1], "testo") && x->num_rows == 2
                      && !strcmp(x->rows[0].cells[1].value, "a") && x->rows[1].cells[1].is_null && !x->error[0],
                      "remote select: %d %d %s", x ? x->num_cols : -1, x ? x->num_rows : -1, x ? x->error : "");
                db_result_free(x);
                x = remote_execute(rdb, "SELECT id FROM rem WHERE id > 99");
                CHECK(x && x->success && x->num_cols == 1 && x->num_rows == 0, "remote empty select: %d", x ? x->num_cols : -1);
                db_result_free(x);
                x = remote_execute(rdb, "SELECT * FROM non_esiste");
                CHECK(x && !x->success && x->error[0], "remote error result: %s", x ? x->error : "");
                db_result_free(x);
                x = remote_execute(rdb, "SELECT 1");
                CHECK(x && x->success && x->num_rows == 1, "remote usable after an error");
                db_result_free(x);
                x = remote_execute(rdb, "DROP TABLE rem");
                db_result_free(x);
                remote_close(rdb);
            }
        }
        close(m2.fd);
        close(m.fd);
        if (s4) { sv_server_stop(s4); pthread_join(th4, NULL); sv_server_free(s4); }
        remove("sv_slow_test.log");

        // P4.21: password di root. Lo stesso utente del sistema entra senza (socket Unix, TCP locale su Linux); un altro
        // utente (finto: SEGVAULT_TEST_OWNER_UID) no, salvo con la password; l'API da un altro utente la vuole come token
        {
            if (system("rm -rf sv_rootpw_dir && mkdir sv_rootpw_dir") != 0) { /* nulla */ }
            char pw[64], pw2[64];
            bool created = false, created2 = true;
            CHECK(!sv_root_password("sv_rootpw_dir", false, pw, sizeof(pw), &created), "no password file: nothing without create");
            CHECK(sv_root_password("sv_rootpw_dir", true, pw, sizeof(pw), &created) && created && strlen(pw) == 20, "root password generated: %s", pw);
            struct stat pst;
            CHECK(stat("sv_rootpw_dir/root-password", &pst) == 0 && (pst.st_mode & 077) == 0, "root-password readable only by the owner");
            CHECK(sv_root_password("sv_rootpw_dir", true, pw2, sizeof(pw2), &created2) && !created2 && !strcmp(pw, pw2), "the same password read back");
            SvServerConfig cfg7 = { .port = 0, .root_password = pw, .quiet = true, .mysql = true, .mysql_port = 0,
                                    .mysql_socket = "sv_test_rootpw.sock" };
            SvServer* s7 = sv_server_start(&cfg7, err, sizeof(err));
            CHECK(s7 != NULL, "server with a root password: %s", err);
            pthread_t th7;
            if (s7) pthread_create(&th7, NULL, run_server, s7);
            int mp7 = s7 ? sv_server_mysql_port(s7) : 0, hp7 = s7 ? sv_server_port(s7) : 0;
            My m7;
            char e7[300], o7[512];
            g_my_plugin = "mysql_native_password";
#ifdef __linux__
            bool ok7 = my_connect(&m7, mp7, "root", "", "t", e7, sizeof(e7));
            CHECK(ok7, "same OS user, local TCP, no password: in (%s)", e7);
            if (ok7) { my_query(&m7, "SELECT 1", o7, sizeof(o7)); CHECK(!strcmp(o7, "1"), "and runs queries: %s", o7); }
            close(m7.fd);
#endif
            {   // socket Unix: SO_PEERCRED
                int uf = socket(AF_UNIX, SOCK_STREAM, 0);
                struct sockaddr_un ua;
                memset(&ua, 0, sizeof(ua));
                ua.sun_family = AF_UNIX;
                snprintf(ua.sun_path, sizeof(ua.sun_path), "sv_test_rootpw.sock");
                struct timeval tvu = { 5, 0 };
                setsockopt(uf, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
                m7.fd = connect(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 ? uf : -1;
                CHECK(my_login_fd(&m7, "root", "", NULL, true, e7, sizeof(e7)), "same OS user, Unix socket, no password: in (%s)", e7);
                close(uf);
            }
            Resp r7 = request(hp7, "GET", "/api/v1/databases", NULL, NULL);
            CHECK(r7.status == 200, "API from the same OS user without a token: %d", r7.status);
            resp_free(&r7);
            {   // stesso utente del sistema, ma da un browser (il sito alla radice di localhost): l'API vuole la password
                Resp rb = request(hp7, "POST", "/api/v1/query", "Origin: http://localhost\r\nContent-Type: text/plain\r\n", "SELECT 1");
                CHECK(rb.status == 401, "API from a browser page on localhost without the root password: %d", rb.status);
                resp_free(&rb);
                rb = request(hp7, "GET", "/api/v1/databases", "Sec-Fetch-Site: same-origin\r\n", NULL);
                CHECK(rb.status == 401, "same-origin GET from a browser (no Origin, Sec-Fetch-Site) refused: %d", rb.status);
                resp_free(&rb);
                rb = request(hp7, "GET", "/api/v1/databases", "Sec-Fetch-Site: none\r\n", NULL);
                CHECK(rb.status == 200, "URL typed in the address bar (Sec-Fetch-Site: none) as the owner: %d", rb.status);
                resp_free(&rb);
                rb = request(hp7, "GET", "/api/v1/databases", NULL, NULL);
                CHECK(rb.status == 200, "a program of the same OS user (no browser headers): still the owner: %d", rb.status);
                resp_free(&rb);
                char hb[160];
                snprintf(hb, sizeof(hb), "Origin: http://localhost\r\nContent-Type: text/plain\r\nAuthorization: Bearer %s\r\n", pw);
                rb = request(hp7, "POST", "/api/v1/query", hb, "SELECT 1");
                CHECK(rb.status == 200, "API from a browser page with the root password: %d %.100s", rb.status, rb.body ? rb.body : "");
                resp_free(&rb);
            }
            setenv("SEGVAULT_TEST_OWNER_UID", "999999", 1);       // ora il client sembra un altro utente del sistema
            CHECK(!my_connect(&m7, mp7, "root", "", "t", e7, sizeof(e7)) && strstr(e7, "1045"), "another OS user without the password: refused (%s)", e7);
            close(m7.fd);
            CHECK(!my_connect(&m7, mp7, "chiunque", "", "t", e7, sizeof(e7)), "another OS user, any name: refused (%s)", e7);
            close(m7.fd);
            bool okp = my_connect(&m7, mp7, "root", pw, "t", e7, sizeof(e7));
            CHECK(okp, "another OS user with the root password (native): in (%s)", e7);
            if (okp) { my_query(&m7, "SELECT 2", o7, sizeof(o7)); CHECK(!strcmp(o7, "2"), "as root: %s", o7); }
            close(m7.fd);
            CHECK(!my_connect(&m7, mp7, "root", "sbagliata", "t", e7, sizeof(e7)), "wrong root password: refused");
            close(m7.fd);
            {   // socket Unix da un altro utente: password in chiaro (canale sicuro) con caching_sha2
                int uf = socket(AF_UNIX, SOCK_STREAM, 0);
                struct sockaddr_un ua;
                memset(&ua, 0, sizeof(ua));
                ua.sun_family = AF_UNIX;
                snprintf(ua.sun_path, sizeof(ua.sun_path), "sv_test_rootpw.sock");
                struct timeval tvu = { 5, 0 };
                setsockopt(uf, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
                m7.fd = connect(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 ? uf : -1;
                CHECK(!my_login_fd(&m7, "root", "", NULL, true, e7, sizeof(e7)), "another OS user, Unix socket, no password: refused");
                close(uf);
                uf = socket(AF_UNIX, SOCK_STREAM, 0);
                setsockopt(uf, SOL_SOCKET, SO_RCVTIMEO, &tvu, sizeof(tvu));
                m7.fd = connect(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 ? uf : -1;
                g_my_plugin = "caching_sha2_password";
                CHECK(my_login_fd(&m7, "root", pw, NULL, true, e7, sizeof(e7)), "another OS user, Unix socket, sha2 with the password: in (%s)", e7);
                g_my_plugin = "mysql_native_password";
                close(uf);
            }
#ifdef __linux__
            r7 = request(hp7, "GET", "/api/v1/databases", NULL, NULL);
            CHECK(r7.status == 401 && r7.body && strstr(r7.body, "root password"), "API from another OS user without a token: %d", r7.status);
            resp_free(&r7);
#endif
            char hdr[128];
            snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s\r\n", pw);
            r7 = request(hp7, "GET", "/api/v1/databases", hdr, NULL);
            CHECK(r7.status == 200, "API with the root password as token: %d", r7.status);
            resp_free(&r7);
            unsetenv("SEGVAULT_TEST_OWNER_UID");
            if (s7) { sv_server_stop(s7); pthread_join(th7, NULL); sv_server_free(s7); }
            if (system("rm -rf sv_rootpw_dir") != 0) { /* nulla */ }
        }

        // P2.16: budget separati per HTTP e MySQL. Prima 64 posti in tutto: con 64 client MySQL inattivi anche
        // GET /api/v1/health rispondeva "too many connections". Con il budget HTTP pieno si chiude la keep-alive
        // inattiva più vecchia invece di rifiutare la richiesta nuova
        {
            SvServerConfig cfg6 = { .port = 0, .token = "tok6", .quiet = true, .mysql = true, .mysql_port = 0, .max_clients = 3, .max_mysql = 4 };
            SvServer* s6 = sv_server_start(&cfg6, err, sizeof(err));
            CHECK(s6 != NULL, "server with small budgets: %s", err);
            pthread_t th6;
            if (s6) pthread_create(&th6, NULL, run_server, s6);
            int hp6 = s6 ? sv_server_port(s6) : 0, mp6 = s6 ? sv_server_mysql_port(s6) : 0;
            My mm[5];
            int nmy = 0;
            for (int i = 0; i < 4; i++) if (my_connect(&mm[i], mp6, "root", "tok6", NULL, e, sizeof(e))) nmy++;
            CHECK(nmy == 4, "4 MySQL connections within the budget: %d", nmy);
            {   // la quinta riceve subito il pacchetto d'errore 1040 al posto del saluto
                mm[4].fd = connect_to(mp6);
                mm[4].seq = 0;
                uint8_t* p5 = NULL; size_t n5 = 0;
                bool got = mm[4].fd >= 0 && my_rd(&mm[4], &p5, &n5);
                CHECK(got && n5 > 3 && p5[0] == 0xFF && p5[1] == (1040 & 0xFF) && p5[2] == (1040 >> 8),
                      "the 5th MySQL connection: error 1040 (%.40s)", got && n5 > 9 ? (const char*)p5 + 9 : "");
                free(p5);
                if (mm[4].fd >= 0) close(mm[4].fd);
            }
            my_query(&mm[0], "SELECT @@max_connections", out, sizeof(out));
            CHECK(!strcmp(out, "4"), "@@max_connections is the MySQL budget: %s", out);
            // tre keep-alive HTTP aperte e inattive (il budget HTTP), poi una quarta richiesta
            int kf[4];
            char* kb[4] = {0};
            size_t kl[4] = {0}, kc[4] = {0};
            const char* req = "GET /api/v1/health HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer tok6\r\n\r\n";
            int ok_h = 0;
            for (int i = 0; i < 4; i++) {
                kf[i] = connect_to(hp6);
                if (kf[i] < 0) continue;
                send_str(kf[i], req, strlen(req));
                Resp rr = read_resp(kf[i], &kb[i], &kl[i], &kc[i]);
                if (rr.status == 200) ok_h++;
                resp_free(&rr);
                usleep(20000);                           // ordine di inattività: la prima è la più vecchia
            }
            CHECK(ok_h == 4, "HTTP answers with all MySQL slots taken and the HTTP budget full: %d of 4 OK", ok_h);
            if (kf[0] >= 0) {
                char b1[16];
                ssize_t g = recv(kf[0], b1, sizeof(b1), 0);
                CHECK(g == 0, "the oldest idle keep-alive was closed to make room (%ld)", (long)g);
            }
            if (kf[3] >= 0) {
                send_str(kf[3], req, strlen(req));
                Resp rr = read_resp(kf[3], &kb[3], &kl[3], &kc[3]);
                CHECK(rr.status == 200, "the newest connection keeps working: %d", rr.status);
                resp_free(&rr);
            }
            for (int i = 0; i < 4; i++) { if (kf[i] >= 0) close(kf[i]); free(kb[i]); }
            for (int i = 0; i < 4 && i < nmy; i++) close(mm[i].fd);
            if (s6) { sv_server_stop(s6); pthread_join(th6, NULL); sv_server_free(s6); }
        }

        // P3.15: gli statement di scrittura non aspettano la fine delle letture lunghe. db_set_user, chiamata dal server
        // prima di ogni statement non di sola lettura, entrava nel motore come "non sicura": aspettava che finissero tutte
        // le letture sospese e intanto nessuna lettura poteva cedere (prova di durata: 124 trasferimenti in 10 s invece
        // di 147 000). 100 UPDATE da soli e poi con 4 thread di scansioni lunghe: il secondo tempo resta vicino al primo
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
        {
            SvServerConfig cfg9 = { .port = 0, .token = "tok9", .quiet = true, .mysql = true, .mysql_port = 0 };
            SvServer* s9 = sv_server_start(&cfg9, err, sizeof(err));
            CHECK(s9 != NULL, "server for writers next to long reads: %s", err);
            pthread_t th9;
            if (s9) pthread_create(&th9, NULL, run_server, s9);
            int mp9 = s9 ? sv_server_mysql_port(s9) : 0;
            My w9, rr[4];
            bool ok9 = s9 && my_connect(&w9, mp9, "root", "tok9", NULL, e, sizeof(e));
            if (ok9) {
                my_query(&w9, "CREATE DATABASE lr", out, sizeof(out));
                my_query(&w9, "USE lr", out, sizeof(out));
                my_query(&w9, "CREATE TABLE lrbig (id INT PRIMARY KEY, pad VARCHAR(80))", out, sizeof(out));
                my_query(&w9, "CREATE TABLE lrw (id INT PRIMARY KEY, n INT)", out, sizeof(out));
                my_query(&w9, "INSERT INTO lrw VALUES (1, 0)", out, sizeof(out));
                static char ins9[200000];
                for (int b9 = 0; b9 < 300000; b9 += 2000) {
                    int k9 = snprintf(ins9, sizeof(ins9), "INSERT INTO lrbig VALUES ");
                    for (int i = b9; i < b9 + 2000; i++) k9 += snprintf(ins9 + k9, sizeof(ins9) - (size_t)k9, "%s(%d,'pad%07dxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx')", i > b9 ? "," : "", i, i);
                    my_query(&w9, ins9, out, sizeof(out));
                }
                double t0 = now_ms();
                for (int i = 0; i < 100; i++) my_query(&w9, "UPDATE lrw SET n = n + 1 WHERE id = 1", out, sizeof(out));
                double alone = now_ms() - t0;
                atomic_int stop9 = 0;
                LrArg la[4];
                pthread_t lt[4];
                int nr = 0;
                for (int i = 0; i < 4; i++)
                    if (my_connect(&rr[i], mp9, "root", "tok9", "lr", e, sizeof(e))) { la[nr] = (LrArg){ &rr[i], &stop9, 0 }; pthread_create(&lt[nr], NULL, lr_thread, &la[nr]); nr++; }
                usleep(100000);
                t0 = now_ms();
                for (int i = 0; i < 100; i++) my_query(&w9, "UPDATE lrw SET n = n + 1 WHERE id = 1", out, sizeof(out));
                double with = now_ms() - t0;
                atomic_store(&stop9, 1);
                int scans = 0;
                for (int i = 0; i < nr; i++) { pthread_join(lt[i], NULL); scans += la[i].n; close(rr[i].fd); }
                my_query(&w9, "SELECT n FROM lrw WHERE id = 1", out, sizeof(out));
                CHECK(!strcmp(out, "200"), "200 updates applied: %s", out);
                CHECK(nr == 4 && scans >= 4, "4 readers scanned (%d scans)", scans);
                CHECK(with < alone * 4 + 400, "100 updates next to 4 long scans: %.0f ms (alone %.0f ms)", with, alone);
                close(w9.fd);
            }
            if (s9) { sv_server_stop(s9); pthread_join(th9, NULL); sv_server_free(s9); }
        }
#endif

        // P2.16: una connessione inattiva costa poco. Ogni thread nuovo azzerava 205 KB di variabili _Thread_local
        // (buffer da 64 KB per thread mai usati da MySQL): 500 client inattivi 122 MB, ora ~64 KB l'uno con il login
        // e una query. (Solo senza sanitizer: ASan / TSan moltiplicano la memoria di ogni thread)
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
        {
            SvServerConfig cfg8 = { .port = 0, .token = "tok8", .quiet = true, .mysql = true, .mysql_port = 0, .max_mysql = 300 };
            SvServer* s8 = sv_server_start(&cfg8, err, sizeof(err));
            CHECK(s8 != NULL, "server for the idle-connection cost: %s", err);
            pthread_t th8;
            if (s8) pthread_create(&th8, NULL, run_server, s8);
            int mp8 = s8 ? sv_server_mysql_port(s8) : 0;
            enum { NIDLE = 200 };
            My* im = calloc(NIDLE, sizeof(My));
            int nim = 0;
            {   // una prima connessione: le strutture create una volta sola non entrano nel conto
                My w8;
                if (s8 && my_connect(&w8, mp8, "root", "tok8", NULL, e, sizeof(e))) { my_query(&w8, "SELECT 1", out, sizeof(out)); close(w8.fd); }
            }
            long rss0 = proc_kb("VmRSS:");
            for (int i = 0; s8 && im && i < NIDLE; i++) {
                if (!my_connect(&im[i], mp8, "root", "tok8", NULL, e, sizeof(e))) break;
                my_query(&im[i], "SELECT 1", out, sizeof(out));
                nim++;
            }
            usleep(200000);
            long rss1 = proc_kb("VmRSS:");
            long per = nim ? (rss1 - rss0) / nim : -1;
            CHECK(nim == NIDLE, "%d logged-in MySQL connections open at once: %d", NIDLE, nim);
            CHECK(per >= 0 && per < 160, "an idle MySQL connection costs %ld KB of RSS (limit 160; was ~250)", per);
            for (int i = 0; i < nim; i++) close(im[i].fd);
            free(im);
            if (s8) { sv_server_stop(s8); pthread_join(th8, NULL); sv_server_free(s8); }
        }
#endif

        // servizi accesi e spenti con il server in funzione; le query MySQL e le email nel registro
        SvServerConfig cfg5 = { .port = 0, .token = "tok5", .quiet = true, .mysql_port = 0, .mail_port = 0, .mail_dir = "sv_svc_mail" };
        SvServer* s5 = sv_server_start(&cfg5, err, sizeof(err));
        pthread_t th5;
        pthread_create(&th5, NULL, run_server, s5);
        char e5[300];
        CHECK(!sv_server_service_on(s5, SV_SVC_MYSQL) && sv_server_mysql_port(s5) == 0, "MySQL off at start");
        CHECK(sv_server_service(s5, SV_SVC_MYSQL, true, e5, sizeof(e5)) && sv_server_mysql_port(s5) > 0, "MySQL turned on: %s", e5);
        int mp5 = sv_server_mysql_port(s5);
        My m5;
        CHECK(my_connect(&m5, mp5, "root", "tok5", NULL, e, sizeof(e)), "connect after turning MySQL on: %s", e);
        my_query(&m5, "SELECT 6 * 7", out, sizeof(out));
        CHECK(!strcmp(out, "42"), "query: %s", out);
        SvLogEntry le[4];
        int nle = sv_server_recent(s5, le, 4);
        CHECK(nle >= 1 && !strcmp(le[0].svc, "mysql") && strstr(le[0].path, "SELECT 6 * 7") && !strcmp(le[0].detail, "1 row"),
              "query in the log: %s %s %s", nle ? le[0].svc : "", nle ? le[0].path : "", nle ? le[0].detail : "");
        CHECK(sv_server_service(s5, SV_SVC_MYSQL, false, e5, sizeof(e5)) && !sv_server_service_on(s5, SV_SVC_MYSQL), "MySQL turned off");
        my_query(&m5, "SELECT 1", out, sizeof(out));
        CHECK(!strcmp(out, "read failed") || !strncmp(out, "send", 4), "open MySQL connection closed: %s", out);
        close(m5.fd);
        usleep(300000);
        int fdc = connect_to(mp5);
        CHECK(fdc < 0, "nothing listens on the MySQL port any more");
        if (fdc >= 0) close(fdc);
        r = request(sv_server_port(s5), "GET", "/api/v1/health", NULL, NULL);
        CHECK(r.status == 200, "HTTP untouched by the MySQL switch: %d", r.status);
        resp_free(&r);
        // posta: accesa, un messaggio, nel registro con il servizio "mail"
        CHECK(sv_server_service(s5, SV_SVC_MAIL, true, e5, sizeof(e5)) && sv_server_mail_port(s5) > 0, "mail on: %s", e5);
        int sf = connect_to(sv_server_mail_port(s5));
        char sb[512];
        const char* sm = "HELO x\r\nMAIL FROM:<a@x>\r\nRCPT TO:<b@x>\r\nDATA\r\nSubject: svc test\r\n\r\nhi\r\n.\r\nQUIT\r\n";
        if (send(sf, sm, strlen(sm), 0)) {}
        size_t sg = 0;
        for (;;) { ssize_t g = recv(sf, sb + sg, sizeof(sb) - 1 - sg, 0); if (g <= 0) break; sg += (size_t)g; }
        sb[sg] = 0;
        close(sf);
        nle = sv_server_recent(s5, le, 4);
        CHECK(nle >= 1 && !strcmp(le[0].svc, "mail") && strstr(le[0].detail, "svc test") && strstr(le[0].path, "b@x"),
              "mail in the log: %s %s %s", nle ? le[0].svc : "", nle ? le[0].path : "", nle ? le[0].detail : "");
        CHECK(sv_server_service(s5, SV_SVC_MAIL, false, e5, sizeof(e5)) && sv_server_mail_port(s5) == 0, "mail off");
        r = request(sv_server_port(s5), "GET", "/api/v1/health", NULL, NULL);
        // la voce del registro si scrive dopo la risposta: si aspetta che arrivi
        for (int w5 = 0; w5 < 100 && !((nle = sv_server_recent(s5, le, 1)) == 1 && !strcmp(le[0].svc, "api")); w5++) usleep(10000);
        CHECK(nle == 1 && !strcmp(le[0].svc, "api"), "API requests tagged: %s", nle ? le[0].svc : "");
        resp_free(&r);
        sv_server_stop(s5); pthread_join(th5, NULL); sv_server_free(s5);
        if (system("rm -rf sv_svc_mail")) {}
    }

    {   // U6: il tunnel pubblico si apre e si chiude a server avviato (un cloudflared finto stampa l'indirizzo)
        char fake[700], e6[300], u6[200] = "";
        snprintf(fake, sizeof(fake), "%s/cloudflared", dir);
        FILE* ff = fopen(fake, "w");
        if (ff) { fputs("#!/bin/sh\necho '|  https://fake-tunnel.trycloudflare.com  |' >&2\nsleep 0.3\necho 'INF Registered tunnel connection connIndex=0' >&2\nexec sleep 30\n", ff); fclose(ff); }
        chmod(fake, 0755);
        setenv("SEGVAULT_CLOUDFLARED", fake, 1);
        CHECK(!sv_server_share(s2, "bad name", e6, sizeof(e6)) && e6[0], "share: a bad site name is refused");
        CHECK(sv_server_share(s2, "blog", e6, sizeof(e6)), "share opened: %s", e6);
        for (int w6 = 0; w6 < 300 && !u6[0]; w6++) { usleep(10000); sv_server_share_url(s2, u6, sizeof(u6)); }
        CHECK(!strcmp(u6, "https://fake-tunnel.trycloudflare.com"), "share: public address read: %s", u6);
        CHECK(sv_server_share(s2, "", e6, sizeof(e6)), "share closed");
        sv_server_share_url(s2, u6, sizeof(u6));
        CHECK(!u6[0], "share: no address once closed: %s", u6);
        unsetenv("SEGVAULT_CLOUDFLARED");
    }

    sv_server_stop(s);
    sv_server_stop(s2);
    pthread_join(th, NULL);
    pthread_join(th2, NULL);
    sv_server_free(s);
    sv_server_free(s2);
    db_shutdown();
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd)) {}
    if (g_fail) { printf("server tests: %d of %d checks FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d server checks passed\n", g_tests, g_tests);
    return 0;
}
