// Client MySQL minimo (vedi mysql_client.h): spostato da src/app/migrate_db.c (P4.13) per la replica (PD1)
#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #define sclose closesocket
#else
  #include <errno.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <unistd.h>
  #define sclose close
#endif
#include "mysql_client.h"
#include "../bridge/auth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0                  // Windows / macOS: nessun flag
#endif

static bool rd_n(Mc* m, uint8_t* b, size_t n) {
    for (size_t got = 0; got < n; ) {
        int r = (int)recv(m->fd, (char*)b + got, (int)(n - got > 1 << 20 ? 1 << 20 : n - got), 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

// i pezzi da 16 MB - 1 si uniscono
bool mc_rd(Mc* m, uint8_t** out, size_t* n) {
    uint8_t* b = NULL;
    size_t len = 0;
    for (;;) {
        uint8_t h[4];
        if (!rd_n(m, h, 4)) { free(b); return false; }
        size_t l = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
        m->seq = (uint8_t)(h[3] + 1);
        uint8_t* nb = realloc(b, len + l + 1);
        if (!nb || !rd_n(m, nb + len, l)) { free(nb ? nb : b); return false; }
        b = nb; len += l;
        if (l < 0xffffff) break;
    }
    b[len] = 0;
    *out = b; *n = len;
    return true;
}

static bool wr_all(Mc* m, const uint8_t* p, size_t n) {
    for (size_t s = 0; s < n; ) {
        int r = (int)send(m->fd, (const char*)p + s, (int)(n - s), 0);
        if (r <= 0) return false;
        s += (size_t)r;
    }
    return true;
}

bool mc_wr(Mc* m, const uint8_t* p, size_t n) {
    uint8_t h[4] = { (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), m->seq++ };
    return n < 0xffffff && wr_all(m, h, 4) && wr_all(m, p, n);
}

uint64_t mc_lenenc(const uint8_t* p, size_t n, size_t* pos) {
    if (*pos >= n) return 0;
    uint8_t c = p[(*pos)++];
    if (c < 0xfb) return c;
    int k = c == 0xfc ? 2 : c == 0xfd ? 3 : 8;
    uint64_t v = 0;
    for (int i = 0; i < k && *pos + (size_t)i < n; i++) v |= (uint64_t)p[*pos + i] << (8 * i);
    *pos += (size_t)k;
    return v;
}

void mc_set_err(Mc* m, const uint8_t* p, size_t n) {
    if (n > 9 && p[0] == 0xff) snprintf(m->err, sizeof(m->err), "%u %.*s", (unsigned)(p[1] | p[2] << 8), (int)(n - 9), (const char*)p + 9);
    else if (n > 3 && p[0] == 0xff) snprintf(m->err, sizeof(m->err), "%u %.*s", (unsigned)(p[1] | p[2] << 8), (int)(n - 3), (const char*)p + 3);
    else snprintf(m->err, sizeof(m->err), "unexpected reply from the server");
}

static size_t scramble(const char* plugin, const char* pw, const uint8_t nonce[20], uint8_t out[32]) {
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

void mc_net_init(void) {
#ifdef _WIN32
    static bool done;
    if (!done) { WSADATA w; done = WSAStartup(MAKEWORD(2, 2), &w) == 0; }
#endif
}

// connect al più 10 s per indirizzo (un host che non risponde non blocca per i minuti del sistema)
static bool connect_wait(msock s, const struct sockaddr* a, socklen_t al) {
    int e = 0;
    socklen_t el = sizeof(e);
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    bool ok = connect(s, a, al) == 0;
    if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(s, &w);
        struct timeval tv = { 10, 0 };
        ok = select(0, NULL, &w, NULL, &tv) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&e, &el) == 0 && e == 0;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    bool ok = connect(s, a, al) == 0;
    if (!ok && errno == EINPROGRESS) {              // poll e non select: il server può avere descrittori oltre FD_SETSIZE
        struct pollfd pf = { .fd = s, .events = POLLOUT };
        ok = poll(&pf, 1, 10000) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e == 0;
    }
    fcntl(s, F_SETFL, fl);
#endif
    return ok;
}

bool mc_connect(Mc* m, const char* host, int port, int timeout_s, bool* refused) {
    mc_net_init();
    *refused = false;
    m->fd = MC_NOSOCK;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) { snprintf(m->err, sizeof(m->err), "cannot resolve %s", host); return false; }
    bool made = false;
    for (struct addrinfo* a = res; a && m->fd == MC_NOSOCK; a = a->ai_next) {
        msock s = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (s == MC_NOSOCK) continue;
        made = true;
        if (connect_wait(s, a->ai_addr, (socklen_t)a->ai_addrlen)) m->fd = s;
        else sclose(s);
    }
    if (m->fd != MC_NOSOCK) {
        int one = 1;            // mc_wr manda intestazione e dati a parte: con Nagle ogni domanda aspetta l'ACK ritardato (~40 ms)
        setsockopt(m->fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
    }
    freeaddrinfo(res);
    if (m->fd == MC_NOSOCK) {
        *refused = made;
        if (made) snprintf(m->err, sizeof(m->err), "nothing listens on %s:%d", host, port);
        else snprintf(m->err, sizeof(m->err), "cannot create a socket");
        return false;
    }
    if (timeout_s > 0) {
#ifdef _WIN32
        DWORD tmo = (DWORD)timeout_s * 1000;
#else
        struct timeval tmo = { timeout_s, 0 };
#endif
        // un server che non risponde più non blocca chi legge per sempre
        setsockopt(m->fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
    }
    return true;
}

void mc_close(Mc* m) { if (m->fd != MC_NOSOCK) { sclose(m->fd); m->fd = MC_NOSOCK; } }

void mc_abort(Mc* m) { if (m->fd != MC_NOSOCK) shutdown(m->fd, 2); }   // 2 = SHUT_RDWR / SD_BOTH

bool mc_login(Mc* m, const char* user, const char* pw) {
    uint8_t* p; size_t n;
    if (!mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "no handshake from the server"); return false; }
    if (p[0] == 0xff) { mc_set_err(m, p, n); free(p); return false; }
    size_t vl = strnlen((char*)p + 1, n - 1);
    snprintf(m->version, sizeof(m->version), "%.*s", (int)vl, (char*)p + 1);
    size_t pos = 1 + vl + 1 + 4;
    uint8_t nonce[20] = {0};
    char plugin[64] = "mysql_native_password";
    if (pos + 8 + 19 + 12 > n) { free(p); snprintf(m->err, sizeof(m->err), "short handshake"); return false; }
    memcpy(nonce, p + pos, 8);
    pos += 8 + 1 + 2 + 1 + 2 + 2 + 1 + 10;
    memcpy(nonce + 8, p + pos, 12);
    pos += 13;
    if (pos < n) snprintf(plugin, sizeof(plugin), "%.*s", (int)strnlen((char*)p + pos, n - pos), (char*)p + pos);
    free(p);
    if (strcmp(plugin, "caching_sha2_password")) snprintf(plugin, sizeof(plugin), "mysql_native_password");
    uint8_t tok[32], lg[600];
    size_t tl = scramble(plugin, pw, nonce, tok), k = 0, ul = strlen(user);
    if (ul > 200) { snprintf(m->err, sizeof(m->err), "user name too long"); return false; }
    uint32_t caps = 0x200 | 0x8000 | 0x80000 | 0x20000;   // PROTOCOL_41, SECURE_CONNECTION, PLUGIN_AUTH, MULTI_RESULTS
    for (int i = 0; i < 4; i++) lg[k++] = (uint8_t)(caps >> (8 * i));
    lg[k++] = 0; lg[k++] = 0; lg[k++] = 0; lg[k++] = 1;  // pacchetto massimo: 16 MB
    lg[k++] = 45;                                          // utf8mb4_general_ci
    memset(lg + k, 0, 23); k += 23;
    memcpy(lg + k, user, ul + 1); k += ul + 1;
    lg[k++] = (uint8_t)tl; memcpy(lg + k, tok, tl); k += tl;
    memcpy(lg + k, plugin, strlen(plugin) + 1); k += strlen(plugin) + 1;
    if (!mc_wr(m, lg, k) || !mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "no reply to the login"); return false; }
    for (int step = 0; step < 4; step++) {
        if (p[0] == 0xfe && n > 1) {                       // cambio di plugin
            size_t pl = strnlen((char*)p + 1, n - 1);
            snprintf(plugin, sizeof(plugin), "%.*s", (int)pl, (char*)p + 1);
            memset(nonce, 0, 20);
            if (n >= pl + 2 + 20) memcpy(nonce, p + pl + 2, 20);
            free(p);
            tl = scramble(plugin, pw, nonce, tok);
            if (!mc_wr(m, tok, tl) || !mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "no reply after the auth switch"); return false; }
            continue;
        }
        if (p[0] == 0x01 && n == 2 && p[1] == 0x03) {      // caching_sha2: accesso veloce, segue l'OK
            free(p);
            if (!mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "no OK after the login"); return false; }
            continue;
        }
        if (p[0] == 0x01 && n == 2 && p[1] == 0x04) {
            // shortcut: senza TLS né chiave RSA l'accesso completo di caching_sha2 non si fa; se serve, aggiungere la
            // richiesta della chiave pubblica (0x02) e la cifratura RSA della password
            free(p);
            snprintf(m->err, sizeof(m->err), "the server wants a full caching_sha2_password login: log in once with the mysql client "
                     "there (it caches the password), or switch the user to mysql_native_password");
            return false;
        }
        break;
    }
    bool ok = p[0] == 0;
    if (!ok) mc_set_err(m, p, n);
    free(p);
    return ok;
}

#define MC_MORE_RESULTS 0x0008                     // SERVER_MORE_RESULTS_EXISTS nello stato di OK/EOF

// una risposta già letta in p: OK, errore o un insieme di righe; *status = lo stato finale (per i risultati in più)
static bool mc_result(Mc* m, uint8_t* p, size_t n, McHeadFn head, McRowFn fn, void* ud, uint16_t* status) {
    *status = 0;
    if (p[0] == 0) {
        size_t pos = 1;
        m->affected = mc_lenenc(p, n, &pos);
        m->insert_id = mc_lenenc(p, n, &pos);
        if (pos + 2 <= n) *status = (uint16_t)(p[pos] | p[pos + 1] << 8);
        free(p);
        return true;
    }
    if (p[0] == 0xff) { mc_set_err(m, p, n); free(p); return false; }
    size_t pos = 0;
    int nc = (int)mc_lenenc(p, n, &pos);
    free(p);
    if (nc <= 0 || nc > 4096) { snprintf(m->err, sizeof(m->err), "bad column count"); return false; }
    m->affected = m->insert_id = 0;
    McCol* c = calloc((size_t)nc, sizeof(*c));
    const char** v = calloc((size_t)nc, sizeof(*v));
    size_t* l = calloc((size_t)nc, sizeof(*l));
    bool ok = c && v && l, stop = false;
    for (int i = 0; ok && i < nc; i++) {
        if (!mc_rd(m, &p, &n)) { ok = false; break; }
        pos = 0;
        for (int k = 0; k < 6; k++) {                                                            // catalog ... org_name
            uint64_t s = mc_lenenc(p, n, &pos);
            if (k == 4 && pos <= n) snprintf(c[i].name, sizeof(c[i].name), "%.*s", (int)(s < n - pos ? s : n - pos), (const char*)p + pos);
            pos += (size_t)s;
        }
        pos++;                                                                                   // 0x0c
        if (pos + 7 <= n) { c[i].charset = (uint16_t)(p[pos] | p[pos + 1] << 8); c[i].type = p[pos + 6]; }
        free(p);
    }
    if (ok && mc_rd(m, &p, &n)) free(p); else ok = false;  // EOF dopo le colonne
    if (ok && head && !head(ud, nc, c)) stop = true;
    while (ok) {
        if (!mc_rd(m, &p, &n)) { ok = false; break; }
        if (p[0] == 0xfe && n < 9) { if (n >= 5) *status = (uint16_t)(p[3] | p[4] << 8); free(p); break; }
        if (p[0] == 0xff) { mc_set_err(m, p, n); free(p); ok = false; stop = true; break; }
        pos = 0;
        for (int i = 0; i < nc; i++) {
            if (pos < n && p[pos] == 0xfb) { pos++; v[i] = NULL; l[i] = 0; continue; }
            uint64_t s = mc_lenenc(p, n, &pos);
            if (pos + s > n) s = pos < n ? n - pos : 0;
            v[i] = (const char*)p + pos; l[i] = (size_t)s;
            pos += (size_t)s;
        }
        // se fn si ferma, le righe che restano si leggono e si scartano (la connessione resta usabile)
        if (fn && !stop && !fn(ud, nc, c, v, l)) stop = true;
        free(p);
    }
    if (!ok && !stop) snprintf(m->err, sizeof(m->err), "connection lost while reading rows");
    free(c); free(v); free(l);
    return ok && !stop;
}

bool mc_query_cols(Mc* m, const char* sql, McHeadFn head, McRowFn fn, void* ud) {
    size_t sl = strlen(sql);
    uint8_t* q = malloc(sl + 1);
    if (!q) { snprintf(m->err, sizeof(m->err), "out of memory"); return false; }
    q[0] = 3;
    memcpy(q + 1, sql, sl);
    m->seq = 0;
    bool sent = mc_wr(m, q, sl + 1);
    free(q);
    uint8_t* p; size_t n;
    if (!sent || !mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "connection lost"); return false; }
    uint16_t st;
    bool ok = mc_result(m, p, n, head, fn, ud, &st);
    // shortcut: i risultati dopo il primo (CALL, più istruzioni) si leggono e si scartano; se servono, mostrarli in schede
    while (st & MC_MORE_RESULTS) {
        uint64_t af = m->affected, id = m->insert_id;
        if (!mc_rd(m, &p, &n)) { snprintf(m->err, sizeof(m->err), "connection lost"); return false; }
        if (!mc_result(m, p, n, NULL, NULL, NULL, &st) && ok) { ok = false; }
        m->affected = af; m->insert_id = id;
    }
    return ok;
}

bool mc_query(Mc* m, const char* sql, McRowFn fn, void* ud) { return mc_query_cols(m, sql, NULL, fn, ud); }
