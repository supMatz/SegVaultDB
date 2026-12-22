// Test del server web come ambiente di sviluppo: siti per nome (virtual host automatici e --site),
// cruscotto, elenco dei file e reverse proxy verso un dev server (con WebSocket).
//   make test_web && ./test_web
#include "src/server/server.h"
#include "src/bridge/db_api.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <time.h>
#include "harness.h"

// P4.10: un dev server finto (test_web --fake-dev PORTA FILE_PID): risponde "fake dev <pid>", /crash lo fa uscire
static int fake_dev(int port, const char* pidfile) {
    FILE* f = fopen(pidfile, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(l, (struct sockaddr*)&a, sizeof(a)) || listen(l, 8)) return 1;
    for (;;) {
        int c = accept(l, NULL, NULL);
        if (c < 0) continue;
        char req[2048];
        ssize_t g = recv(c, req, sizeof(req) - 1, 0);
        req[g > 0 ? g : 0] = 0;
        bool crash = strstr(req, "GET /crash") != NULL;
        char body[64], resp[256];
        int bl = snprintf(body, sizeof(body), "fake dev %d", (int)getpid());
        int rl = snprintf(resp, sizeof(resp), "HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", bl, body);
        if (send(c, resp, (size_t)rl, MSG_NOSIGNAL) < 0) {}
        close(c);
        if (crash) return 3;
    }
}
static int read_pid(const char* path) {
    FILE* f = fopen(path, "r");
    int v = 0;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    return v;
}
static bool pid_alive(int pid) {
    if (pid <= 0 || kill(pid, 0) != 0) return false;
    char st[64], path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);         // (uno zombie non conta)
    FILE* f = fopen(path, "r");
    char state = 0;
    if (f) { if (fscanf(f, "%*d %63s %c", st, &state) != 2) state = 0; fclose(f); }
    return state != 'Z';
}


static int connect_to(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return -1; }
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static void wr(int fd, const char* p, size_t n) {
    while (n) { ssize_t w = send(fd, p, n, MSG_NOSIGNAL); if (w <= 0) return; p += w; n -= (size_t)w; }
}

// legge una risposta HTTP completa (Content-Length, chunked decodificato o fino alla chiusura)
typedef struct { int status; char head[8192]; char* body; size_t len; } Resp;

static bool read_resp(int fd, Resp* r, bool head_only) {
    memset(r, 0, sizeof(*r));
    char buf[65536];
    buf[0] = 0;
    size_t have = 0;
    char* he = NULL;
    while (!(he = strstr(buf, "\r\n\r\n"))) {
        ssize_t g = recv(fd, buf + have, sizeof(buf) - 1 - have, 0);
        if (g <= 0) return false;
        have += (size_t)g;
        buf[have] = 0;
    }
    size_t hl = (size_t)(he - buf) + 4;
    snprintf(r->head, sizeof(r->head), "%.*s", (int)hl, buf);
    r->status = atoi(buf + 9);
    size_t extra = have - hl;
    char* rest = buf + hl;
    const char* cl = strcasestr(r->head, "\r\nContent-Length:");
    bool chunked = strcasestr(r->head, "Transfer-Encoding: chunked") != NULL;
    size_t cap = 1 << 20;
    r->body = malloc(cap);
    if (head_only || r->status == 304 || r->status == 204 || r->status == 101) {
        r->body[0] = 0;
        return true;
    }
    if (cl && !chunked) {
        size_t want = (size_t)atol(cl + 17);
        memcpy(r->body, rest, extra);
        r->len = extra;
        while (r->len < want) { ssize_t g = recv(fd, r->body + r->len, want - r->len, 0); if (g <= 0) break; r->len += (size_t)g; }
    } else if (chunked) {
        // raccoglie tutto il grezzo finché non arriva il pezzo finale, poi decodifica
        char* raw = malloc(cap);
        size_t rl = extra;
        memcpy(raw, rest, extra);
        raw[rl] = 0;
        while (!strstr(raw, "\r\n0\r\n\r\n") && strncmp(raw, "0\r\n\r\n", 5)) {
            ssize_t g = recv(fd, raw + rl, cap - 1 - rl, 0);
            if (g <= 0) break;
            rl += (size_t)g;
            raw[rl] = 0;
        }
        char* p = raw;
        for (;;) {
            size_t n = strtoul(p, &p, 16);
            p = strstr(p, "\r\n") + 2;
            if (!n) break;
            memcpy(r->body + r->len, p, n);
            r->len += n;
            p += n + 2;
        }
        free(raw);
    } else {
        memcpy(r->body, rest, extra);
        r->len = extra;
        for (;;) { ssize_t g = recv(fd, r->body + r->len, cap - 1 - r->len, 0); if (g <= 0) break; r->len += (size_t)g; }
    }
    r->body[r->len] = 0;
    return true;
}

// P2.4: intestazione mandata a gocce oltre i 10 s: 408 e connessione chiusa (slowloris); corpo mandato a gocce
// (meno di 1 KB/s oltre i 10 s): connessione chiusa, il posto si libera. Risultati controllati da main
typedef struct { int port; char head[512]; ssize_t hn; bool body_conn, body_closed; double body_secs; } Slow;

static void* slow_head(void* arg) {
    Slow* sl = arg;
    int fd = connect_to(sl->port);
    const char* parts[] = { "GET / HTTP/1.1\r\n", "Host: blog.loc", "alhost\r\nX-A: 1" };
    for (int i = 0; i < 3 && fd >= 0; i++) {
        if (send(fd, parts[i], strlen(parts[i]), MSG_NOSIGNAL) < 0) break;
        if (i < 2) sleep(6);
    }
    sl->hn = fd >= 0 ? recv(fd, sl->head, sizeof(sl->head) - 1, 0) : -1;
    if (sl->hn > 0) sl->head[sl->hn] = '\0';
    if (fd >= 0) close(fd);
    return NULL;
}

static void* slow_body(void* arg) {
    Slow* sl = arg;
    int fd = connect_to(sl->port);
    const char* h = "POST /api/v1/query HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 100000\r\n\r\n{";
    if (fd >= 0 && send(fd, h, strlen(h), MSG_NOSIGNAL) > 0) {
        sl->body_conn = true;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < 30 && !sl->body_closed; i++) {       // un byte ogni 0,5 s per al massimo 15 s
            if (send(fd, " ", 1, MSG_NOSIGNAL) < 0) sl->body_closed = true;
            struct timeval tv = { 0, 500000 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            char b2[64];
            ssize_t g = recv(fd, b2, sizeof(b2), 0);
            if (g == 0 || (g < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) sl->body_closed = true;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        sl->body_secs = (double)(t1.tv_sec - t0.tv_sec);
    }
    if (fd >= 0) close(fd);
    return NULL;
}

static Resp get(int port, const char* host, const char* path) {
    Resp r = {0};
    int fd = connect_to(port);
    char q[2048];
    int n = snprintf(q, sizeof(q), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    wr(fd, q, (size_t)n);
    if (!read_resp(fd, &r, false)) r.status = -1;
    close(fd);
    if (!r.body) { r.body = malloc(1); r.body[0] = 0; }
    return r;
}

static bool has(const Resp* r, const char* s) { return r->body && strstr(r->body, s); }

// come get, con intestazioni in più (righe "Nome: valore\r\n")
static Resp get_h(int port, const char* host, const char* path, const char* extra) {
    Resp r = {0};
    int fd = connect_to(port);
    char q[2048];
    int n = snprintf(q, sizeof(q), "GET %s HTTP/1.1\r\nHost: %s\r\n%sConnection: close\r\n\r\n", path, host, extra);
    wr(fd, q, (size_t)n);
    if (!read_resp(fd, &r, false)) r.status = -1;
    close(fd);
    if (!r.body) { r.body = malloc(1); r.body[0] = 0; }
    return r;
}

// una pagina di amministrazione: su SV_ADMIN_HOST, dopo l'accesso col link monouso del server (cookie di sessione)
static Resp adm_get(SvServer* s, int port, const char* path) {
    char link[400], hh[100], ck[300] = "", ex[400];
    snprintf(hh, sizeof(hh), SV_ADMIN_HOST ":%d", port);
    if (sv_server_admin_link(s, NULL, link, sizeof(link))) {
        const char* lp = strstr(link, "/.segvault/login");
        int fd = connect_to(port);
        char q[1024], buf[8192];
        int n = snprintf(q, sizeof(q), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", lp ? lp : "/", hh);
        wr(fd, q, (size_t)n);
        size_t have = 0;
        for (ssize_t g; have < sizeof(buf) - 1 && (g = recv(fd, buf + have, sizeof(buf) - 1 - have, 0)) > 0; ) have += (size_t)g;
        buf[have] = 0;
        close(fd);
        const char* c = strstr(buf, "sv_admin=");
        if (c) snprintf(ck, sizeof(ck), "%.*s", (int)strcspn(c, ";\r\n"), c);
    }
    snprintf(ex, sizeof(ex), "Cookie: %s\r\n", ck);
    return get_h(port, hh, path, ex);
}

static void put(const char* path, const char* content) {
    FILE* f = fopen(path, "wb");
    fputs(content, f);
    fclose(f);
}

// ── finto dev server (il backend del proxy) ──

static int g_backend_port;
static char g_last_head[8192];
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;

static void backend_conn(int fd) {
    char buf[65536];
    size_t have = 0;
    char* he;
    buf[0] = 0;
    while (!(he = strstr(buf, "\r\n\r\n"))) {
        ssize_t g = recv(fd, buf + have, sizeof(buf) - 1 - have, 0);
        if (g <= 0) { close(fd); return; }
        have += (size_t)g;
        buf[have] = 0;
    }
    size_t hl = (size_t)(he - buf) + 4;
    pthread_mutex_lock(&g_mx);
    snprintf(g_last_head, sizeof(g_last_head), "%.*s", (int)hl, buf);
    pthread_mutex_unlock(&g_mx);
    char path[1024];
    sscanf(buf, "%*s %1023s", path);
    const char* cl = strcasestr(buf, "\r\nContent-Length:");
    size_t blen = cl ? (size_t)atol(cl + 17) : 0;
    while (have < hl + blen) { ssize_t g = recv(fd, buf + have, sizeof(buf) - 1 - have, 0); if (g <= 0) break; have += (size_t)g; }
    buf[have] = 0;
    char out[70000];
    int n;
    if (!strcmp(path, "/hello")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 11\r\nConnection: keep-alive\r\nX-Backend: yes\r\n\r\nhello world");
        wr(fd, out, (size_t)n);
    } else if (!strcmp(path, "/chunked")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nuno, \r\n3;ext=1\r\ndue\r\n0\r\nX-Trailer: t\r\n\r\n");
        wr(fd, out, (size_t)n);
        // un backend che ignora "Connection: close": il proxy deve capire da solo dove finisce
        usleep(300000);
    } else if (!strcmp(path, "/eof")) {
        n = snprintf(out, sizeof(out), "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nfino alla chiusura");
        wr(fd, out, (size_t)n);
    } else if (!strcmp(path, "/echo")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 201 Created\r\nContent-Length: %zu\r\n\r\n%s", have - hl, buf + hl);
        wr(fd, out, (size_t)n);
    } else if (!strcmp(path, "/big")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n");
        wr(fd, out, (size_t)n);
        memset(out, 'x', 50000);
        for (int i = 0; i < 20; i++) wr(fd, out, 50000);
    } else if (!strcmp(path, "/short-status")) {          // riga di stato troncata + corpo lungo (P3.9)
        n = snprintf(out, sizeof(out), "HTTP/1.\r\nContent-Length: 4000\r\n\r\n");
        memset(out + n, 'y', 4000);
        wr(fd, out, (size_t)n + 4000);
    } else if (!strcmp(path, "/continue")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n");
        wr(fd, out, (size_t)n);
    } else if (!strcmp(path, "/ws")) {
        n = snprintf(out, sizeof(out), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n");
        wr(fd, out, (size_t)n);
        if (have > hl) wr(fd, buf + hl, have - hl);           // byte arrivati insieme alla richiesta
        for (;;) {                                            // eco
            ssize_t g = recv(fd, out, sizeof(out), 0);
            if (g <= 0) break;
            if (g >= 4 && !memcmp(out, "quit", 4)) break;
            wr(fd, out, (size_t)g);
        }
    } else {
        n = snprintf(out, sizeof(out), "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found");
        wr(fd, out, (size_t)n);
    }
    close(fd);
}

static void* backend_conn_thread(void* a) { backend_conn((int)(intptr_t)a); return NULL; }

static void* backend_main(void* a) {
    int lfd = (int)(intptr_t)a;
    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) return NULL;
        pthread_t t;
        pthread_create(&t, NULL, backend_conn_thread, (void*)(intptr_t)fd);
        pthread_detach(t);
    }
}

static int start_backend(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0 };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(lfd, (struct sockaddr*)&a, sizeof(a));
    listen(lfd, 16);
    socklen_t al = sizeof(a);
    getsockname(lfd, (struct sockaddr*)&a, &al);
    pthread_t t;
    pthread_create(&t, NULL, backend_main, (void*)(intptr_t)lfd);
    pthread_detach(t);
    return ntohs(a.sin_port);
}

static int free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0 };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd, (struct sockaddr*)&a, sizeof(a));
    socklen_t al = sizeof(a);
    getsockname(fd, (struct sockaddr*)&a, &al);
    close(fd);
    return ntohs(a.sin_port);
}

static void* run_server(void* s) { sv_server_run((SvServer*)s); return NULL; }

int main(int argc, char** argv) {
    if (argc == 4 && !strcmp(argv[1], "--fake-dev")) return fake_dev(atoi(argv[2]), argv[3]);
    // protezione dalla ricorsione (come test_php): un figlio con argomenti inattesi non rilancia la suite
    if (getenv("SV_TEST_WEB_CHILD")) { fprintf(stderr, "test_web: started as a child with unexpected arguments, refusing to recurse\n"); return 3; }
    setenv("SV_TEST_WEB_CHILD", "1", 1);
    char self[1024];
    ssize_t sl = readlink("/proc/self/exe", self, sizeof(self) - 1);
    self[sl > 0 ? sl : 0] = 0;
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    char tmp[] = "/tmp/sv_web_XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    char data[300], www[300], p[600];
    snprintf(data, sizeof(data), "%s/data", tmp);
    snprintf(www, sizeof(www), "%s/www", tmp);
    mkdir(data, 0755);
    mkdir(www, 0755);
    if (!db_init(data)) { printf("db_init failed\n"); return 1; }

    // siti: blog (index.html), lara (Laravel: public/index.html), files (nessun index), other (cartella esterna)
    snprintf(p, sizeof(p), "%s/blog", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/blog/index.html", www); put(p, "<h1>blog home</h1>");
    snprintf(p, sizeof(p), "%s/blog/style.css", www); put(p, "body{color:red}");
    snprintf(p, sizeof(p), "%s/blog/conf.inc", www); put(p, "<?php $pw = 'inc-secret';");
    snprintf(p, sizeof(p), "%s/blog/page.phtml", www); put(p, "<?php $pw = 'phtml-secret';");
    snprintf(p, sizeof(p), "%s/blog/bk", www); mkdir(p, 0755);                       // CR-B6: un BACKUP TO dentro un sito
    snprintf(p, sizeof(p), "%s/blog/bk/users.dat", www); put(p, "user root salt hash 1 -");
    snprintf(p, sizeof(p), "%s/blog/bk/segvault.db", www); put(p, "pages");
    snprintf(p, sizeof(p), "%s/lara", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/lara/artisan", www); put(p, "#!/usr/bin/env php");
    snprintf(p, sizeof(p), "%s/lara/.env", www); put(p, "DB_PASSWORD=segreta");
    snprintf(p, sizeof(p), "%s/lara/public", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/lara/public/index.html", www); put(p, "laravel public");
    snprintf(p, sizeof(p), "%s/files", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/files/report <1>.txt", www); put(p, "dati");
    snprintf(p, sizeof(p), "%s/files/sub", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/files/.hidden", www); put(p, "x");
    snprintf(p, sizeof(p), "%s/other", tmp); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/other/index.html", tmp); put(p, "external site");

    int bport = start_backend();
    g_backend_port = bport;
    char other[400], bk[64], dead[64];
    snprintf(other, sizeof(other), "%s/other", tmp);
    snprintf(bk, sizeof(bk), "http://127.0.0.1:%d", bport);
    snprintf(dead, sizeof(dead), "%d", free_port());
    SvSite sites[] = { { "ext", other, NULL, NULL }, { "app", bk, NULL, NULL }, { "Shop.Example.Com", other, NULL, NULL }, { "down", dead, NULL, NULL } };
    SvServerConfig cfg = { .port = 0, .static_dir = www, .quiet = true, .dir_listing = true, .sites = sites, .n_sites = 4 };
    char err[300];
    SvServer* s = sv_server_start(&cfg, err, sizeof(err));
    if (!s) { printf("server: %s\n", err); return 1; }
    pthread_t th;
    pthread_create(&th, NULL, run_server, s);
    int port = sv_server_port(s);
    Resp r;

    // ogni richiesta del registro sa il suo sito (pannello dei siti della GUI: "Requests" di un sito)
    {
        r = get(port, "blog.localhost", "/");
        free(r.body);
        r = get(port, "localhost", "/api/v1/health");
        free(r.body);
        SvLogEntry lg[SV_LOG_MAX];
        int nl = sv_server_recent(s, lg, SV_LOG_MAX);
        bool blog = false, api = false;
        for (int i = 0; i < nl; i++) {
            if (!strcmp(lg[i].path, "/") && !strcmp(lg[i].site, "blog")) blog = true;
            if (!strcmp(lg[i].path, "/api/v1/health") && !lg[i].site[0]) api = true;
        }
        CHECK(blog && api, "log entries carry the site (blog: %d, api without a site: %d)", blog, api);
    }

    // P2.4: le due prove sui client lenti aspettano ~10 s ciascuna: girano in thread mentre il resto va avanti
    Slow slow = { .port = port };
    pthread_t slow_t[2];
    pthread_create(&slow_t[0], NULL, slow_head, &slow);
    pthread_create(&slow_t[1], NULL, slow_body, &slow);
    // P2.3: intestazioni oltre --max-header-size: 431 (qui 8 KB; predefinito 64 KB)
    {
        SvServerConfig hc = { .port = 0, .quiet = true, .max_header = 8 << 10 };
        SvServer* hs = sv_server_start(&hc, err, sizeof(err));
        pthread_t ht;
        pthread_create(&ht, NULL, run_server, hs);
        char big[12000];
        int bl = snprintf(big, sizeof(big), "GET /api/v1/health HTTP/1.1\r\nHost: localhost\r\nX-Pad: %09000d\r\nConnection: close\r\n\r\n", 0);
        int fd = connect_to(sv_server_port(hs));
        wr(fd, big, (size_t)bl);
        Resp hr = {0};
        CHECK(read_resp(fd, &hr, false) && hr.status == 431, "9 KB of headers with --max-header-size 8: %d", hr.status);
        free(hr.body);
        close(fd);
        fd = connect_to(port);                           // il server predefinito (64 KB) le accetta
        wr(fd, big, (size_t)bl);
        CHECK(read_resp(fd, &hr, false) && hr.status == 200, "the same headers with the default limit: %d", hr.status);
        free(hr.body);
        close(fd);
        sv_server_stop(hs);
        pthread_join(ht, NULL);
        sv_server_free(hs);
    }

    // ── siti automatici ──
    r = get(port, "blog.localhost", "/");
    CHECK(r.status == 200 && has(&r, "blog home"), "blog.localhost: %d %s", r.status, r.body);
    free(r.body);
    r = get(port, "BLOG.localhost:8080", "/style.css");
    CHECK(r.status == 200 && has(&r, "color:red"), "host case and port: %d", r.status);
    free(r.body);
    r = get(port, "blog.localhost", "/conf.inc");
    CHECK(r.status == 403 && !has(&r, "inc-secret"), ".inc never served as text: %d", r.status);
    free(r.body);
    r = get(port, "blog.localhost", "/page.PHTML");
    CHECK(r.status != 200 && !has(&r, "phtml-secret"), ".phtml never served as text: %d", r.status);
    free(r.body);
    r = get(port, "api.blog.localhost", "/");
    CHECK(r.status == 200 && has(&r, "blog home"), "subdomain of a site: %d", r.status);
    free(r.body);
    r = get(port, "blog.test", "/");
    CHECK(r.status == 200 && has(&r, "blog home"), "blog.test: %d", r.status);
    free(r.body);
    r = get(port, "lara.localhost", "/");
    CHECK(r.status == 200 && has(&r, "laravel public"), "Laravel public/ as root: %d %s", r.status, r.body);
    free(r.body);
    r = get(port, "lara.localhost", "/../.env");
    CHECK(r.status == 404 && !has(&r, "segreta"), ".env outside public/: %d", r.status);
    free(r.body);
    r = get(port, "nosuchsite.localhost", "/blog/");
    CHECK(r.status == 200 && has(&r, "blog home"), "unknown site falls back to the web folder: %d", r.status);
    free(r.body);
    r = get(port, "nosuchsite.localhost", "/");           // dove sarebbe comparso il cruscotto: il sito non c'è
    CHECK(r.status == 404 && has(&r, "No site called") && has(&r, "nosuchsite") && !has(&r, "<h2>Services"),
          "unknown site home page: 404 with the reason, not the dashboard: %d", r.status);
    free(r.body);
    r = get(port, "localhost", "/blog/style.css");
    CHECK(r.status == 200, "plain localhost still serves the web folder: %d", r.status);
    free(r.body);
    r = get(port, "x..localhost", "/");
    CHECK((r.status == 200 || r.status == 302) && has(&r, "SegVault"), "odd host name: %d", r.status);
    free(r.body);

    // ── siti con nome ──
    r = get(port, "ext.localhost", "/");
    CHECK(r.status == 200 && has(&r, "external site"), "--site NAME=DIR: %d", r.status);
    free(r.body);
    r = get(port, "shop.example.com", "/");
    CHECK(r.status == 200 && has(&r, "external site"), "full host name: %d", r.status);
    free(r.body);

    // ── cruscotto ed elenco dei file ──
    // il cruscotto sta su SV_ADMIN_HOST: sulla pagina principale di localhost (senza index) un rimando, non i dati
    r = get(port, "localhost", "/");
    CHECK(r.status == 302 && !has(&r, "Services") && strstr(r.head, "Location: http://" SV_ADMIN_HOST), "localhost home: redirect to the admin host: %d", r.status);
    free(r.body);
    r = adm_get(s, port, "/.segvault/");
    CHECK(r.status == 200 && has(&r, "blog.localhost:") && has(&r, "Laravel") && has(&r, "lara/public") &&
          has(&r, "http://127.0.0.1:") && has(&r, ">app.localhost") && has(&r, "Services"), "dashboard: %d %.300s", r.status, r.body);
    free(r.body);
    r = adm_get(s, port, "/.segvault/");
    CHECK(has(&r, "<link rel=\"icon\" href=\"data:image/png;base64,") && has(&r, "class=\"brand\"><img src=\"data:image/png"),
          "dashboard: SegVault icon as favicon and in the top bar");
    free(r.body);
    r = get(port, SV_ADMIN_HOST, "/.segvault/");
    CHECK(r.status == 401 && !has(&r, "Services"), "dashboard without the session cookie: %d", r.status);
    free(r.body);
    // non sull'host di un sito: il suo codice (plugin, pacchetti npm) lo leggerebbe con una fetch della stessa origine
    r = get(port, "blog.localhost", "/.segvault/");
    CHECK(!has(&r, "Services"), "no dashboard on a site's host: %d", r.status);
    free(r.body);
    r = get(port, "files.localhost", "/");
    CHECK(r.status == 200 && has(&r, "report%20%3C1%3E.txt") && has(&r, "report &lt;1&gt;.txt") && has(&r, "sub/") && !has(&r, ".hidden"),
          "directory listing: %d %s", r.status, r.body);
    free(r.body);
    r = get(port, "files.localhost", "/sub");
    CHECK(r.status == 301, "folder redirect: %d", r.status);
    free(r.body);

    // ── reverse proxy ──
    r = get(port, "app.localhost", "/hello");
    CHECK(r.status == 200 && !strcmp(r.body, "hello world") && strcasestr(r.head, "X-Backend: yes") &&
          strcasestr(r.head, "Connection: close"), "proxy: %d [%s] %s", r.status, r.body, r.head);
    free(r.body);
    pthread_mutex_lock(&g_mx);
    CHECK(strcasestr(g_last_head, "Host: app.localhost") && strcasestr(g_last_head, "X-Forwarded-For: 127.0.0.1") &&
          strcasestr(g_last_head, "Connection: close") && strcasestr(g_last_head, "X-Forwarded-Proto: http"), "forwarded headers: %s", g_last_head);
    pthread_mutex_unlock(&g_mx);
    r = get(port, "app.localhost", "/api/v1/health");
    CHECK(r.status == 404 && has(&r, "not found") && !has(&r, "SegVault"), "the whole path space belongs to the app: %d %s", r.status, r.body);
    free(r.body);
    r = get(port, "app.localhost", "/short-status");
    CHECK(r.status == 502, "a malformed status line from the backend is refused (502): %d", r.status);
    free(r.body);
    r = get(port, "app.localhost", "/eof");
    CHECK(r.status == 200 && has(&r, "fino alla chiusura"), "body until close: %d %s", r.status, r.body);
    free(r.body);
    r = get(port, "app.localhost", "/big");
    CHECK(r.status == 200 && r.len == 1000000, "large body: %d %zu", r.status, r.len);
    free(r.body);
    r = get(port, "app.localhost", "/continue");
    CHECK(r.status == 204, "1xx skipped: %d", r.status);
    free(r.body);

    {   // keep-alive: Content-Length, chunked (backend che non chiude), POST con corpo, sulla stessa connessione
        int fd = connect_to(port);
        const char* q1 = "GET /hello HTTP/1.1\r\nHost: app.localhost\r\n\r\n";
        wr(fd, q1, strlen(q1));
        CHECK(read_resp(fd, &r, false) && r.status == 200 && !strcmp(r.body, "hello world") && strcasestr(r.head, "Connection: keep-alive"),
              "keep-alive 1: %d %s", r.status, r.head);
        free(r.body);
        const char* q2 = "GET /chunked HTTP/1.1\r\nHost: app.localhost\r\n\r\n";
        wr(fd, q2, strlen(q2));
        CHECK(read_resp(fd, &r, false) && r.status == 200 && !strcmp(r.body, "uno, due"), "chunked: %d [%s]", r.status, r.body);
        free(r.body);
        const char* q3 = "POST /echo HTTP/1.1\r\nHost: app.localhost\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nciao\r\n6\r\n mondo\r\n0\r\n\r\n";
        wr(fd, q3, strlen(q3));
        CHECK(read_resp(fd, &r, false) && r.status == 201 && !strcmp(r.body, "ciao mondo"), "POST body (chunked in, length out): %d [%s]", r.status, r.body);
        free(r.body);
        const char* q4 = "HEAD /hello HTTP/1.1\r\nHost: app.localhost\r\n\r\n";
        wr(fd, q4, strlen(q4));
        CHECK(read_resp(fd, &r, true) && r.status == 200, "HEAD: %d", r.status);
        free(r.body);
        wr(fd, q1, strlen(q1));
        CHECK(read_resp(fd, &r, false) && r.status == 200 && !strcmp(r.body, "hello world"), "after HEAD: %d [%s]", r.status, r.body);
        free(r.body);
        close(fd);
    }
    {   // WebSocket: 101 e poi byte nei due sensi (anche quelli mandati insieme alla richiesta)
        int fd = connect_to(port);
        const char* q = "GET /ws HTTP/1.1\r\nHost: app.localhost\r\nConnection: keep-alive, Upgrade\r\nUpgrade: websocket\r\n"
                        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\nearly";
        wr(fd, q, strlen(q));
        char buf[4096];
        size_t have = 0;
        while (have < sizeof(buf) - 1) {
            ssize_t g = recv(fd, buf + have, sizeof(buf) - 1 - have, 0);
            if (g <= 0) break;
            have += (size_t)g;
            buf[have] = 0;
            if (strstr(buf, "early")) break;
        }
        buf[have] = 0;
        CHECK(strstr(buf, "101 Switching") && strcasestr(buf, "Upgrade: websocket") && strstr(buf, "\r\n\r\nearly"), "upgrade: %s", buf);
        pthread_mutex_lock(&g_mx);
        CHECK(strcasestr(g_last_head, "Connection: Upgrade") && strcasestr(g_last_head, "Upgrade: websocket") &&
              strcasestr(g_last_head, "Sec-WebSocket-Key: dGhl"), "upgrade headers forwarded: %s", g_last_head);
        pthread_mutex_unlock(&g_mx);
        wr(fd, "ping-123", 8);
        ssize_t g = recv(fd, buf, sizeof(buf) - 1, 0);
        buf[g > 0 ? g : 0] = 0;
        CHECK(!strcmp(buf, "ping-123"), "websocket echo: [%s]", buf);
        wr(fd, "quit", 4);
        g = recv(fd, buf, sizeof(buf), 0);
        CHECK(g == 0, "closed with the backend: %zd", g);
        close(fd);
    }
    r = get(port, "down.localhost", "/");
    CHECK(r.status == 502 && has(&r, "not answering") && has(&r, "npm run dev"), "dev server down: %d %s", r.status, r.body);
    free(r.body);

    // ── API: un sito *.localhost è un'origine locale ──
    {
        int fd = connect_to(port);
        const char* q = "GET /api/v1/health HTTP/1.1\r\nHost: blog.localhost\r\nConnection: close\r\n\r\n";
        wr(fd, q, strlen(q));
        CHECK(read_resp(fd, &r, false) && r.status == 200 && strstr(r.body, "SegVault"), "API from blog.localhost: %d", r.status);
        free(r.body);
        close(fd);
    }
    // CR-B6: i file del formato SegVault non si servono mai
    r = get(port, "blog.localhost", "/bk/users.dat");
    CHECK(r.status == 404 && !has(&r, "salt"), "users.dat not served: %d", r.status);
    free(r.body);
    r = get(port, "blog.localhost", "/bk/SEGVAULT.DB");
    CHECK(r.status == 404, "segvault.db not served: %d", r.status);
    free(r.body);
    // CR-A2: le pagine di un sito non usano l'API di amministrazione (Origin == Host non basta), neppure senza Origin;
    // dall'indirizzo del server (localhost) la modalità aperta resta com'era
    {
        static const char* const Q[] = {
            "POST /api/v1/query HTTP/1.1\r\nHost: blog.localhost\r\nOrigin: http://blog.localhost\r\nContent-Type: application/json\r\n"
            "Content-Length: 21\r\nConnection: close\r\n\r\n{\"sql\":\"SELECT 1\"}   ",
            "POST /api/v1/query HTTP/1.1\r\nHost: blog.localhost\r\nContent-Type: application/json\r\n"
            "Content-Length: 21\r\nConnection: close\r\n\r\n{\"sql\":\"SELECT 1\"}   ",
            "POST /api/v1/query HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
            "Content-Length: 21\r\nConnection: close\r\n\r\n{\"sql\":\"SELECT 1\"}   " };
        static const int WANT[] = { 403, 403, 200 };
        for (int i = 0; i < 3; i++) {
            int fd = connect_to(port);
            wr(fd, Q[i], strlen(Q[i]));
            bool got = read_resp(fd, &r, false);
            CHECK(got && r.status == WANT[i], "API query case %d: %d %s", i, r.status, r.body ? r.body : "");
            free(r.body);
            close(fd);
        }
    }

    // CR-B6: BACKUP TO da SQL non scrive nelle cartelle servite (radice web e siti esterni); di nuovo sì a server fermo
    {
        char q[700];
        snprintf(q, sizeof(q), "BACKUP TO '%s/blog/dump'", www);
        QueryResult* br = db_execute(q);
        CHECK(br && !br->success && strstr(br->error, "web server"), "no BACKUP TO into the web root: %s", br ? br->error : "");
        db_result_free(br);
        snprintf(q, sizeof(q), "BACKUP TO '%s/other/dump'", tmp);
        br = db_execute(q);
        CHECK(br && !br->success && strstr(br->error, "web server"), "no BACKUP TO into a site folder: %s", br ? br->error : "");
        db_result_free(br);
    }

    pthread_join(slow_t[0], NULL);
    pthread_join(slow_t[1], NULL);
    CHECK(slow.hn > 0 && strstr(slow.head, " 408 "), "slow request headers cut at the deadline: %s", slow.head);
    CHECK(slow.body_conn, "slow body: connect");
    CHECK(slow.body_closed && slow.body_secs >= 9 && slow.body_secs <= 14,
          "slow request body: connection closed after the grace period (%.0f s)", slow.body_secs);

    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);
    {
        char q[700];
        snprintf(q, sizeof(q), "BACKUP TO '%s/other/dump'", tmp);
        QueryResult* br = db_execute(q);
        CHECK(br && br->success, "BACKUP TO allowed once the server is stopped: %s", br ? br->error : "");
        db_result_free(br);
    }

    // ── senza elenco dei file e senza siti automatici ──
    SvServerConfig c2 = { .port = 0, .static_dir = www, .quiet = true, .no_auto_sites = true };
    s = sv_server_start(&c2, err, sizeof(err));
    pthread_create(&th, NULL, run_server, s);
    port = sv_server_port(s);
    r = get(port, "localhost", "/files/");
    CHECK(r.status == 404, "listing off: %d", r.status);
    free(r.body);
    r = get(port, "blog.localhost", "/");
    CHECK(r.status == 302 && has(&r, "SegVault") && !has(&r, "blog home"), "auto sites off (the admin pages moved, no blog): %d", r.status);
    free(r.body);
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    // porte occupate: tutte in un messaggio, con il programma che le usa
    {
        SvServerConfig c4 = { .port = 0, .quiet = true };
        SvServer* busy = sv_server_start(&c4, err, sizeof(err));
        int bp = sv_server_port(busy);
        SvServerConfig c5 = { .port = bp, .quiet = true, .mail = true, .mail_port = bp, .mail_dir = tmp };
        SvServer* x = sv_server_start(&c5, err, sizeof(err));
        char want[64];
        snprintf(want, sizeof(want), "port %d (web) is in use by test_web", bp);
        CHECK(!x && strstr(err, want) && strstr(err, "(mail catcher) is in use"), "busy ports reported with their owner: %s", err);
        char who[160];
        CHECK(sv_port_owner(bp, who, sizeof(who)) && strstr(who, "test_web") && strstr(who, " (pid "), "port owner: %s", who);
        // P4.22: la porta dell'errore e la prima libera dopo; su quella il server parte e il sito risponde
        CHECK(sv_busy_port(err) == bp, "busy port read from the error: %d (%s)", sv_busy_port(err), err);
        CHECK(sv_busy_port("cannot listen on 127.0.0.1:8484 (port in use?)") == 8484 && sv_busy_port("socket() failed") == 0 &&
              sv_busy_port(NULL) == 0, "busy port from the other messages");
        // P4.22: la porta la tiene un altro SegVault -> il suo pid, e lo si chiude (solo se è davvero SegVault)
        CHECK(sv_busy_segvault_pid("port 8484 (web) is in use by segvault-server (pid 4242)") == 4242 &&
              sv_busy_segvault_pid("port 8484 (web) is in use by SegVault.exe (pid 77)") == 77 &&
              sv_busy_segvault_pid("port 8484 (web) is in use by nginx (pid 4242)") == 0 &&
              sv_busy_segvault_pid("cannot listen on 127.0.0.1:8484 (port in use?)") == 0 && sv_busy_segvault_pid(NULL) == 0,
              "pid of the other SegVault read from the error");
        {
            char own[96];
            snprintf(own, sizeof(own), "port 1 (web) is in use by segvault (pid %d)", (int)getpid());
            CHECK(sv_busy_segvault_pid(own) == 0, "our own pid is never offered");
            pid_t sv = fork();
            if (sv == 0) { prctl(PR_SET_NAME, "segvault-dummy"); for (;;) pause(); }
            pid_t notsv = fork();
            if (notsv == 0) { prctl(PR_SET_NAME, "not-ours"); for (;;) pause(); }
            usleep(50000);
            char se[300] = "";
            bool refused = !sv_stop_segvault(notsv, 500, se, sizeof(se));
            CHECK(refused && strstr(se, "not SegVault") && kill(notsv, 0) == 0, "a process that is not SegVault is left alone: %s", se);
            se[0] = '\0';
            bool stopped = sv_stop_segvault(sv, 3000, se, sizeof(se));
            int wst = 0;
            CHECK(stopped && waitpid(sv, &wst, 0) == sv && WIFSIGNALED(wst) && WTERMSIG(wst) == SIGTERM,
                  "the notsv SegVault is closed with SIGTERM: %s", se);
            kill(notsv, SIGKILL); waitpid(notsv, NULL, 0);
        }
        int np = sv_next_free_port("127.0.0.1", bp);
        int hold = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in ha = { .sin_family = AF_INET, .sin_port = htons((uint16_t)np), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        bool held = np > 0 && bind(hold, (struct sockaddr*)&ha, sizeof(ha)) == 0 && listen(hold, 1) == 0;
        int np2 = sv_next_free_port("127.0.0.1", bp);
        CHECK(np > bp && held && np2 > np, "next free port skips the busy ones: %d -> %d, then %d", bp, np, np2);
        close(hold);
        SvServerConfig c6 = { .port = np2, .quiet = true, .static_dir = www };
        SvServer* s6 = sv_server_start(&c6, err, sizeof(err));
        pthread_t t6;
        if (s6) pthread_create(&t6, NULL, run_server, s6);
        r = s6 ? get(np2, "blog.localhost", "/") : (Resp){0};
        CHECK(s6 && sv_server_port(s6) == np2 && r.status == 200 && has(&r, "blog home"), "site on the proposed port answers: %d (%s)", r.status, s6 ? "" : err);
        free(r.body);
        if (s6) { sv_server_stop(s6); pthread_join(t6, NULL); sv_server_free(s6); }
        SvServerConfig c7 = { .port = 0, .quiet = true, .mysql = true, .mysql_port = bp };
        x = sv_server_start(&c7, err, sizeof(err));
        CHECK(!x && sv_busy_port(err) == bp && strstr(err, "(MySQL)"), "busy MySQL port read from the error: %s", err);
        if (x) sv_server_free(x);
        sv_server_free(busy);
    }

    // ── P4.10: processi tenuti in vita con il sito: un dev server dietro al proxy, riavviato se esce, fermato col server ──
    {
        int dport = sv_next_free_port("127.0.0.1", 20000 + (int)(getpid() % 20000));
        char pidf[400], childf[400], cmd[2000], tgt[16];
        snprintf(pidf, sizeof(pidf), "%s/dev.pid", tmp);
        snprintf(childf, sizeof(childf), "%s/child.pid", tmp);
        // (anche un figlio in background: fermare il sito deve fermare tutto il gruppo)
        snprintf(cmd, sizeof(cmd), "sleep 600 & echo $! > '%s'; exec '%s' --fake-dev %d '%s'", childf, self, dport, pidf);
        snprintf(tgt, sizeof(tgt), "%d", dport);
        SvSite ps[1] = { { "devapp", tgt, NULL, cmd } };
        SvServerConfig c8 = { .port = 0, .quiet = true, .sites = ps, .n_sites = 1 };
        SvServer* s8 = sv_server_start(&c8, err, sizeof(err));
        CHECK(s8 != NULL, "server with a site process: %s", s8 ? "" : err);
        pthread_t t8;
        if (s8) pthread_create(&t8, NULL, run_server, s8);
        int p8 = s8 ? sv_server_port(s8) : 0;
        Resp rr = {0};
        for (int i = 0; i < 50 && s8; i++) {                 // il dev server parte con il server
            free(rr.body);
            rr = get(p8, "devapp.localhost", "/");
            if (rr.status == 200 && has(&rr, "fake dev")) break;
            usleep(100000);
        }
        CHECK(rr.status == 200 && has(&rr, "fake dev"), "the proxy reaches the site's process: %d %.80s", rr.status, rr.body ? rr.body : "");
        free(rr.body);
        int pid1 = read_pid(pidf), child1 = read_pid(childf);
        rr = get(p8, "devapp.localhost", "/crash");
        free(rr.body);
        rr = (Resp){0};
        int pid2 = 0;
        for (int i = 0; i < 80 && s8; i++) {                 // uscito: riavviato (dopo 2 s)
            usleep(100000);
            pid2 = read_pid(pidf);
            if (pid2 && pid2 != pid1) {
                free(rr.body);
                rr = get(p8, "devapp.localhost", "/");
                if (rr.status == 200) break;
            }
        }
        CHECK(pid1 > 0 && pid2 > 0 && pid2 != pid1 && rr.status == 200, "a process that exits is restarted: pid %d -> %d (%d)", pid1, pid2, rr.status);
        free(rr.body);
        CHECK(!pid_alive(child1), "the old background child went with its process (%d)", child1);
        int child2 = read_pid(childf);
        if (s8) { sv_server_stop(s8); pthread_join(t8, NULL); sv_server_free(s8); }
        usleep(200000);
        CHECK(pid2 > 0 && !pid_alive(pid2) && child2 > 0 && !pid_alive(child2), "stopping the server stops the process and its children (%d, %d)", pid2, child2);

        // segvault.json "procs": solo con --allow-procs, alla prima richiesta al sito
        char pj[400], mk[500], js[1200];
        snprintf(pj, sizeof(pj), "%s/projp", www); mkdir(pj, 0755);
        snprintf(mk, sizeof(mk), "%s/worker.pid", tmp);
        snprintf(js, sizeof(js), "{ \"procs\": [ { \"name\": \"worker\", \"command\": \"echo $$ > '%s'; exec sleep 600\" } ] }", mk);
        snprintf(p, sizeof(p), "%s/segvault.json", pj); put(p, js);
        snprintf(p, sizeof(p), "%s/index.html", pj); put(p, "project");
        for (int allow = 0; allow < 2; allow++) {
            remove(mk);
            SvServerConfig c9 = { .port = 0, .quiet = true, .static_dir = www, .allow_procs = allow != 0 };
            SvServer* s9 = sv_server_start(&c9, err, sizeof(err));
            pthread_t t9;
            if (s9) pthread_create(&t9, NULL, run_server, s9);
            rr = s9 ? get(sv_server_port(s9), "projp.localhost", "/") : (Resp){0};
            CHECK(rr.status == 200 && has(&rr, "project"), "project site answers (%d)", rr.status);
            free(rr.body);
            int wp = 0;
            for (int i = 0; i < 30 && !wp; i++) { usleep(100000); wp = read_pid(mk); }
            if (!allow) CHECK(wp == 0, "without --allow-procs the project's processes do not start");
            else CHECK(wp > 0 && pid_alive(wp), "with --allow-procs the project's process starts on the first request (%d)", wp);
            if (s9) { sv_server_stop(s9); pthread_join(t9, NULL); sv_server_free(s9); }
            usleep(200000);
            if (allow) CHECK(wp > 0 && !pid_alive(wp), "and stops with the server (%d)", wp);
        }
    }

    // ── P4.12: condivisione con un tunnel (cloudflared finto): solo il sito, mai l'API né le pagine di amministrazione ──
    {
        char cf[400], argsf[400], sc[2400];
        snprintf(cf, sizeof(cf), "%s/cloudflared", tmp);
        snprintf(argsf, sizeof(argsf), "%s/cf.args", tmp);
        // la seconda volta (dopo un'uscita) cloudflared dà un altro indirizzo; $$ resta il pid dopo exec
        snprintf(sc, sizeof(sc), "#!/bin/sh\necho \"$*\" > '%s'\necho $$ > '%s.pid'\nid=abc; [ -f '%s.ran' ] && id=def; touch '%s.ran'\n"
                 "echo '2026-12-04T10:00:00Z INF +--------------------------------------------+'\n"
                 "echo \"2026-12-04T10:00:00Z INF |  https://fake-share-$id.trycloudflare.com  |\"\n"
                 "echo '2026-12-04T10:00:01Z INF Registered tunnel connection connIndex=0'\nexec sleep 600\n", argsf, argsf, argsf, argsf);
        put(cf, sc);
        chmod(cf, 0755);
        setenv("SEGVAULT_CLOUDFLARED", cf, 1);
        SvServerConfig c10 = { .port = 0, .quiet = true, .static_dir = www, .share = "blog" };
        SvServer* s10 = sv_server_start(&c10, err, sizeof(err));
        unsetenv("SEGVAULT_CLOUDFLARED");
        CHECK(s10 != NULL, "server with --share: %s", s10 ? "" : err);
        pthread_t t10;
        if (s10) pthread_create(&t10, NULL, run_server, s10);
        int p10 = s10 ? sv_server_port(s10) : 0;
        char url[200] = "";
        for (int i = 0; i < 50 && s10 && !url[0]; i++) { usleep(100000); sv_server_share_url(s10, url, sizeof(url)); }
        CHECK(!strcmp(url, "https://fake-share-abc.trycloudflare.com"), "public address read from cloudflared: '%s'", url);
        char args[600] = "", want_url[80];
        FILE* af = fopen(argsf, "r");
        if (af) { if (!fgets(args, sizeof(args), af)) args[0] = 0; fclose(af); }
        snprintf(want_url, sizeof(want_url), "--url http://127.0.0.1:%d", p10);
        CHECK(strstr(args, want_url) && strstr(args, "--http-host-header blog.localhost"), "tunnel to this server, Host rewritten to the site: %s", args);
        // richieste come le passa il tunnel: da 127.0.0.1, con le intestazioni di Cloudflare
        r = get_h(p10, "blog.localhost", "/", "Cf-Ray: 8f00-FRA\r\nCf-Connecting-Ip: 203.0.113.9\r\n");
        CHECK(r.status == 200 && has(&r, "blog home"), "the shared site answers through the tunnel: %d", r.status);
        free(r.body);
        r = get_h(p10, "blog.localhost", "/api/v1/health", "Cf-Ray: 8f00-FRA\r\n");
        CHECK(r.status == 403 && has(&r, "public share"), "the database API is not shared: %d %.80s", r.status, r.body);
        free(r.body);
        r = get_h(p10, "localhost", "/.segvault/", "Cf-Connecting-Ip: 203.0.113.9\r\n");
        CHECK(r.status == 403 && !has(&r, "Services"), "the dashboard is not shared: %d", r.status);
        free(r.body);
        r = get_h(p10, "localhost", "/", "X-Forwarded-For: 198.51.100.7\r\n");
        CHECK(!has(&r, "Services"), "a request forwarded by another tunnel (X-Forwarded-For) is not local either: %d", r.status);
        free(r.body);
        r = get_h(p10, "localhost", "/api/v1/health", "X-Forwarded-For: 127.0.0.1\r\n");
        CHECK(r.status == 200, "a local proxy (X-Forwarded-For: 127.0.0.1) still reaches the API: %d", r.status);
        free(r.body);
        // cloudflared muore: l'indirizzo vecchio sparisce subito, quello nuovo arriva al riavvio
        char pidf[420], pids[32] = "";
        snprintf(pidf, sizeof(pidf), "%s.pid", argsf);
        FILE* pf = fopen(pidf, "r");
        if (pf) { if (!fgets(pids, sizeof(pids), pf)) pids[0] = 0; fclose(pf); }
        if (atoi(pids) > 0) kill(atoi(pids), SIGTERM);
        bool cleared = false;
        for (int i = 0; i < 100 && s10 && !cleared; i++) { usleep(50000); sv_server_share_url(s10, url, sizeof(url)); cleared = !url[0]; }
        CHECK(cleared, "the dead tunnel's address is dropped: '%s'", url);
        for (int i = 0; i < 100 && s10 && !url[0]; i++) { usleep(100000); sv_server_share_url(s10, url, sizeof(url)); }
        CHECK(!strcmp(url, "https://fake-share-def.trycloudflare.com"), "the restarted tunnel's new address: '%s'", url);
        if (s10) { sv_server_stop(s10); pthread_join(t10, NULL); sv_server_free(s10); }
        SvServerConfig c11 = { .port = 0, .quiet = true, .static_dir = www, .share = "blog" };
        setenv("SEGVAULT_CLOUDFLARED", "/nonexistent/cloudflared", 1);
        setenv("PATH", "/nonexistent", 1);
        SvServer* s11 = sv_server_start(&c11, err, sizeof(err));
        CHECK(!s11 && strstr(err, "cloudflared"), "without cloudflared --share says what to install: %s", err);
        if (s11) sv_server_free(s11);
        unsetenv("SEGVAULT_CLOUDFLARED");
        setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1);
    }

    // ── programmi CGI (--cgi): sh, Perl, Python ──
    {
        char cg[400], f[500];
        snprintf(cg, sizeof(cg), "%s/cgi", tmp);
        mkdir(cg, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin", cg); mkdir(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/env.cgi", cg);
        put(f, "#!/bin/sh\nprintf 'Content-Type: text/plain\\r\\nX-Cgi: yes\\r\\n\\r\\n'\n"
               "echo \"method=$REQUEST_METHOD query=$QUERY_STRING info=$PATH_INFO script=$SCRIPT_NAME gw=$GATEWAY_INTERFACE\"\n"
               "echo \"body=$(cat)\"\necho \"cwd=$(basename \"$(pwd)\")\"\necho oops >&2\n");
        chmod(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/fds.cgi", cg);                // P2.10: quali descrittori eredita
        put(f, "#!/bin/sh\nprintf 'Content-Type: text/plain\\n\\n'\nls /proc/$$/fd | sort -n | tr '\\n' ' '\n");
        chmod(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/count.cgi", cg);              // P2.4: corpo grande, letto da disco
        put(f, "#!/bin/sh\nprintf 'Content-Type: text/plain\\n\\n'\nn=$(wc -c | tr -d ' ')\necho \"bytes=$n\"\n");
        chmod(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/status.cgi", cg);
        put(f, "#!/bin/sh\nprintf 'Status: 404 Not Found\\nContent-Type: text/html\\n\\n<p>custom 404</p>'\n");
        chmod(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/slow.cgi", cg);
        put(f, "#!/bin/sh\nsleep 5\necho\n");
        chmod(f, 0755);
        snprintf(f, sizeof(f), "%s/cgi-bin/noperl.pl", cg);
        put(f, "#!/nonexistent/bin/notaninterpreter\nprint 1;\n");
        snprintf(f, sizeof(f), "%s/hello.pl", cg);
        put(f, "#!/usr/bin/perl\nprint \"Content-Type: text/plain\\n\\n\";\nprint \"perl $ENV{QUERY_STRING}\";\n");
        snprintf(f, sizeof(f), "%s/hello.py", cg);
        put(f, "#!/usr/bin/env python3\nimport os, sys\nprint('Content-Type: text/plain')\nprint()\n"
               "print('python', os.environ.get('REQUEST_METHOD'), sys.stdin.read())\n");
        snprintf(f, sizeof(f), "%s/ext.py", cg);                         // niente "#!": l'interprete viene dall'estensione
        put(f, "print('Content-Type: text/plain')\nprint()\nprint('by ext', end='')\n");
        snprintf(f, sizeof(f), "%s/cgi-bin/plain.cgi", cg);              // né "#!" né eseguibile
        put(f, "echo hi\n");
        SvServerConfig cc = { .port = 0, .static_dir = cg, .quiet = true, .cgi = true, .timeout_ms = 1500 };
        SvServer* sc = sv_server_start(&cc, err, sizeof(err));
        pthread_t tc;
        pthread_create(&tc, NULL, run_server, sc);
        int cp = sv_server_port(sc);
        r = get(cp, "localhost", "/cgi-bin/fds.cgi");
        CHECK(r.status == 200 && r.body && !strncmp(r.body, "0 1 2 ", 6) && strlen(r.body) <= 10,
              "a CGI program inherits only stdin / stdout / stderr: %s", r.body ? r.body : "");
        free(r.body);
        r = get(cp, "localhost", "/cgi-bin/env.cgi/extra/path?a=1&b=2");
        CHECK(r.status == 200 && strcasestr(r.head, "X-Cgi: yes") && has(&r, "method=GET query=a=1&b=2 info=/extra/path script=/cgi-bin/env.cgi gw=CGI/1.1") &&
              has(&r, "cwd=cgi-bin"), "sh CGI: %d %s", r.status, r.body);
        free(r.body);
        {
            int fd = connect_to(cp);
            const char* q = "POST /cgi-bin/env.cgi HTTP/1.1\r\nHost: localhost\r\nContent-Length: 9\r\nConnection: close\r\n\r\nname=anna";
            wr(fd, q, strlen(q));
            CHECK(read_resp(fd, &r, false) && r.status == 200 && strstr(r.body, "method=POST") && strstr(r.body, "body=name=anna"),
                  "POST body on stdin: %d %s", r.status, r.body);
            free(r.body);
            close(fd);
        }
        SvLogEntry le;
        CHECK(sv_server_recent(sc, &le, 1) == 1 && !strcmp(le.svc, "cgi") && strstr(le.detail, "oops"), "stderr in the log: %s %s", le.svc, le.detail);
        {   // P2.4: un corpo di 5 MB passa dal file temporaneo al programma intero, e la richiesta che lo segue
            // sulla stessa connessione (pipelining) non va persa
            size_t big = 5u << 20;
            char head[200];
            int hl = snprintf(head, sizeof(head), "POST /cgi-bin/count.cgi HTTP/1.1\r\nHost: localhost\r\nContent-Length: %zu\r\n\r\n", big);
            const char* next = "GET /cgi-bin/count.cgi HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            size_t tot = (size_t)hl + big + strlen(next);
            char* msg = malloc(tot);
            memcpy(msg, head, (size_t)hl);
            for (size_t i = 0; i < big; i++) msg[hl + i] = (char)('a' + i % 26);
            memcpy(msg + hl + big, next, strlen(next));
            int fd = connect_to(cp);
            wr(fd, msg, tot);
            free(msg);
            char all[16384];
            size_t al = 0;
            ssize_t g;
            while (al < sizeof(all) - 1 && (g = recv(fd, all + al, sizeof(all) - 1 - al, 0)) > 0) al += (size_t)g;
            all[al] = 0;
            char* b1 = strstr(all, "bytes=5242880");
            CHECK(!strncmp(all, "HTTP/1.1 200", 12) && b1, "5 MB body through the spool file: %.200s", all);
            CHECK(b1 && strstr(b1, "HTTP/1.1 200") && strstr(b1, "bytes=0"), "pipelined request after a spooled body: %.400s", all);
            close(fd);
        }
        r = get(cp, "localhost", "/cgi-bin/status.cgi");
        CHECK(r.status == 404 && has(&r, "custom 404"), "Status: header: %d %s", r.status, r.body);
        free(r.body);
        r = get(cp, "localhost", "/cgi-bin/slow.cgi");
        CHECK(r.status == 504, "time limit: %d", r.status);
        free(r.body);
        r = get(cp, "localhost", "/cgi-bin/noperl.pl");
        CHECK(r.status == 502 && has(&r, "interpreter not found"), "missing interpreter: %d %s", r.status, r.body);
        free(r.body);
        if (system("command -v perl >/dev/null 2>&1") == 0) {
            r = get(cp, "localhost", "/hello.pl?x=7");
            CHECK(r.status == 200 && !strcmp(r.body, "perl x=7"), "Perl: %d [%s]", r.status, r.body);
            free(r.body);
        }
        if (system("command -v python3 >/dev/null 2>&1") == 0) {
            int fd = connect_to(cp);
            const char* q = "PUT /hello.py HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nConnection: close\r\n\r\nciao!";
            wr(fd, q, strlen(q));
            CHECK(read_resp(fd, &r, false) && r.status == 200 && strstr(r.body, "python PUT ciao!"), "Python: %d [%s]", r.status, r.body);
            free(r.body);
            close(fd);
        }
        r = get(cp, "localhost", "/cgi-bin/plain.cgi");
        CHECK(r.status == 502 && has(&r, "not executable"), "no #! and not executable: %d %s", r.status, r.body);
        free(r.body);
        if (system("command -v python3 >/dev/null 2>&1") == 0) {
            r = get(cp, "localhost", "/ext.py");
            CHECK(r.status == 200 && r.body && !strcmp(r.body, "by ext"), "interpreter from the extension: %d [%s]", r.status, r.body);
            free(r.body);
        }
        sv_server_stop(sc); pthread_join(tc, NULL); sv_server_free(sc);
        // senza --cgi non si esegue niente
        SvServerConfig cn = { .port = 0, .static_dir = cg, .quiet = true };
        sc = sv_server_start(&cn, err, sizeof(err));
        pthread_create(&tc, NULL, run_server, sc);
        r = get(sv_server_port(sc), "localhost", "/cgi-bin/env.cgi");
        CHECK(r.status == 403 && !has(&r, "REQUEST_METHOD") && has(&r, "--cgi"), "cgi off: neither run nor shown: %d %s", r.status, r.body);
        free(r.body);
        sv_server_stop(sc); pthread_join(tc, NULL); sv_server_free(sc);
    }

    // configurazioni sbagliate
    SvSite bad1[] = { { "../x", www, NULL, NULL } };
    SvServerConfig c3 = { .port = 0, .quiet = true, .sites = bad1, .n_sites = 1 };
    CHECK(!sv_server_start(&c3, err, sizeof(err)) && strstr(err, "invalid site name"), "bad name: %s", err);
    SvSite bad2[] = { { "a", "/nonexistent/folder", NULL, NULL } };
    c3.sites = bad2;
    CHECK(!sv_server_start(&c3, err, sizeof(err)) && strstr(err, "not found"), "bad folder: %s", err);
    SvSite bad3[] = { { "a", "http://127.0.0.1:99999", NULL, NULL } };
    c3.sites = bad3;
    CHECK(!sv_server_start(&c3, err, sizeof(err)) && strstr(err, "invalid address"), "bad port: %s", err);

    db_shutdown();
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", tmp);
    if (system(cmd)) {}
    printf("test_web: %d checks, %d failed\n", g_tests, g_fail);
    return g_fail ? 1 : 0;
}
