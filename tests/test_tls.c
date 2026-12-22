// Test di HTTPS e HTTP/2 (src/server/tls.c, h2.c). Il client è curl (HTTP/2 vero, verifica dei
// certificati con la CA locale): senza curl o senza OpenSSL il test viene saltato.
//   make test_tls && ./test_tls
#include "src/server/server.h"
#include "src/server/tls.h"
#include "src/bridge/db_api.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "harness.h"


static char g_ca[600];

// comando della shell, uscita raccolta (al più 64 KB)
static char* sh_out(const char* cmd) {
    FILE* p = popen(cmd, "r");
    char* out = calloc(1, 65536);
    if (!p) return out;
    size_t n = fread(out, 1, 65535, p);
    out[n] = 0;
    pclose(p);
    return out;
}

// esegue curl e ne raccoglie l'uscita
static char* run(const char* args) {
    char cmd[8192];
    snprintf(cmd, sizeof(cmd), "curl -s --max-time 20 --cacert '%s' %s 2>/dev/null", g_ca, args);
    FILE* p = popen(cmd, "r");
    if (!p) return strdup("");
    size_t cap = 1 << 16, n = 0;
    char* out = malloc(cap);
    size_t got;
    while ((got = fread(out + n, 1, cap - n - 1, p)) > 0) {
        n += got;
        if (cap - n < 4096) { cap *= 2; out = realloc(out, cap); }
    }
    out[n] = 0;
    pclose(p);
    return out;
}

static int count(const char* s, const char* w) {
    int k = 0;
    for (const char* p = s; (p = strstr(p, w)); p += strlen(w)) k++;
    return k;
}

static void put(const char* path, const char* content) {
    FILE* f = fopen(path, "wb");
    fputs(content, f);
    fclose(f);
}

static void* run_server(void* s) { sv_server_run((SvServer*)s); return NULL; }

// numero massimo di thread del processo mentre gira il carico
static atomic_int g_thr_max, g_thr_stop;
static void* thread_monitor(void* a) {
    (void)a;
    while (!atomic_load(&g_thr_stop)) {
        int n = sv_process_threads();
        if (n > atomic_load(&g_thr_max)) atomic_store(&g_thr_max, n);
        usleep(20 * 1000);
    }
    return NULL;
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    if (system("curl --version 2>/dev/null | grep -q HTTP2") != 0) { printf("test_tls: curl with HTTP/2 not found, skipped\n"); return 0; }
    char tmp[] = "/tmp/sv_tls_XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    char data[300], www[300], certs[300], p[600];
    snprintf(data, sizeof(data), "%s/data", tmp);
    snprintf(www, sizeof(www), "%s/www", tmp);
    snprintf(certs, sizeof(certs), "%s/certs", tmp);
    mkdir(data, 0755);
    mkdir(www, 0755);
    if (!db_init(data)) { printf("db_init failed\n"); return 1; }
    snprintf(p, sizeof(p), "%s/shop", www); mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/shop/index.html", www); put(p, "shop home");
    snprintf(p, sizeof(p), "%s/shop/yes.txt", www); put(p, "https seen");
    snprintf(p, sizeof(p), "%s/shop/no.txt", www); put(p, "plain http");
    snprintf(p, sizeof(p), "%s/shop/.htaccess", www);
    put(p, "RewriteEngine On\nRewriteCond %{HTTPS} on\nRewriteRule ^check$ yes.txt [L]\nRewriteRule ^check$ no.txt [L]\n");
    for (int i = 0; i < 120; i++) {
        char c[64];
        snprintf(p, sizeof(p), "%s/shop/m%d.css", www, i);
        snprintf(c, sizeof(c), "body{order:%d}", i);
        put(p, c);
    }
    // file grande (oltre le finestre di flusso iniziali di HTTP/2)
    snprintf(p, sizeof(p), "%s/shop/big.bin", www);
    FILE* f = fopen(p, "wb");
    for (int i = 0; i < 3000000; i++) fputc((i * 7 + i / 1000) & 0xff, f);
    fclose(f);

    SvServerConfig cfg = { .port = 0, .static_dir = www, .quiet = true, .https = true, .https_port = 0, .cert_dir = certs, .http2 = true };
    char err[300];
    SvServer* s = sv_server_start(&cfg, err, sizeof(err));
    if (!s && strstr(err, "OpenSSL")) { printf("test_tls: %s, skipped\n", err); return 0; }
    if (!s) { printf("server: %s\n", err); return 1; }
    snprintf(g_ca, sizeof(g_ca), "%s/ca.crt", certs);
    struct stat st;
    CHECK(stat(g_ca, &st) == 0, "CA created");
    char key[600];
    snprintf(key, sizeof(key), "%s/ca.key", certs);
    CHECK(stat(key, &st) == 0 && (st.st_mode & 077) == 0, "CA key private: %o", st.st_mode & 0777);
    snprintf(key, sizeof(key), "%s/sites.key", certs);
    CHECK(stat(key, &st) == 0 && (st.st_mode & 077) == 0, "site key private: %o", st.st_mode & 0777);
    pthread_t th;
    pthread_create(&th, NULL, run_server, s);
    int hp = sv_server_https_port(s), port = sv_server_port(s);
    CHECK(hp > 0, "https port");
    char a[2048];
    char* o;

    // certificato del sito (SNI) verificato con la CA, HTTP/2
    snprintf(a, sizeof(a), "-w ' %%{http_version} %%{ssl_verify_result}' https://shop.localhost:%d/", hp);
    o = run(a);
    CHECK(strstr(o, "shop home 2 0"), "h2 + verified certificate: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "--http1.1 -w ' %%{http_version}' https://shop.localhost:%d/ https://shop.localhost:%d/yes.txt", hp, hp);
    o = run(a);
    CHECK(strstr(o, "shop home 1.1") && strstr(o, "https seen 1.1"), "HTTP/1.1 over TLS, keep-alive: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "-w ' %%{http_version}' https://localhost:%d/api/v1/health", hp);
    o = run(a);
    CHECK(strstr(o, "\"server\":\"SegVault\"") && strstr(o, " 2"), "localhost certificate, API over h2: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "https://127.0.0.1:%d/api/v1/health", hp);
    o = run(a);
    CHECK(strstr(o, "SegVault"), "IP address in the certificate: [%s]", o);
    free(o);

    // il sito sa che è HTTPS (%{HTTPS} nel .htaccess); su HTTP no
    snprintf(a, sizeof(a), "https://shop.localhost:%d/check", hp);
    o = run(a);
    CHECK(!strcmp(o, "https seen"), "HTTPS flag over h2: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "--http1.1 https://shop.localhost:%d/check", hp);
    o = run(a);
    CHECK(!strcmp(o, "https seen"), "HTTPS flag over h1: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "http://shop.localhost:%d/check", port);
    o = run(a);
    CHECK(!strcmp(o, "plain http"), "plain HTTP: [%s]", o);
    free(o);

    // molte richieste insieme su una connessione
    {
        char* big = malloc(200000);
        int k = snprintf(big, 200000, "--parallel --parallel-max 100 -w '[%%{http_version}]'");
        for (int i = 0; i < 120; i++) k += snprintf(big + k, 200000 - (size_t)k, " https://shop.localhost:%d/m%d.css", hp, i);
        o = run(big);
        CHECK(count(o, "body{order:") == 120 && count(o, "[2]") == 120, "120 parallel h2 requests: %d %d", count(o, "body{order:"), count(o, "[2]"));
        free(o);
        free(big);
    }
    // file grande: finestre di flusso
    {
        char out[400];
        snprintf(out, sizeof(out), "%s/dl.bin", tmp);
        snprintf(a, sizeof(a), "-o '%s' -w '%%{size_download}' https://shop.localhost:%d/big.bin", out, hp);
        o = run(a);
        CHECK(!strcmp(o, "3000000"), "3 MB download: [%s]", o);
        free(o);
        char cmd[1300];
        snprintf(cmd, sizeof(cmd), "cmp -s '%s' '%s/shop/big.bin'", out, www);
        CHECK(system(cmd) == 0, "download identical");
        snprintf(a, sizeof(a), "-r 1000-1009 -w ' %%{http_code}' -o /dev/null https://shop.localhost:%d/big.bin", hp);
        o = run(a);
        CHECK(strstr(o, "206"), "Range over h2: [%s]", o);
        free(o);
    }
    // corpi delle richieste: con Content-Length e senza (chunked verso il server interno)
    snprintf(a, sizeof(a), "-H 'Content-Type: application/json' -d '{\"sql\":\"SELECT 40 + 2 AS x\"}' https://localhost:%d/api/v1/query", hp);
    o = run(a);
    CHECK(strstr(o, "42"), "POST over h2: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "-H 'Content-Type: application/json' -H 'Transfer-Encoding:' -T - https://localhost:%d/api/v1/query <<'EOF'\n{\"sql\":\"SELECT 'ok' AS x\"}\nEOF\n", hp);
    o = run(a);
    CHECK(strstr(o, "\"ok\""), "body without length over h2: [%s]", o);
    free(o);
    // HEAD, 304, 404
    snprintf(a, sizeof(a), "-I https://shop.localhost:%d/big.bin", hp);
    o = run(a);
    CHECK(strstr(o, "HTTP/2 200") && strstr(o, "content-length: 3000000"), "HEAD: [%s]", o);
    free(o);
    snprintf(a, sizeof(a), "-o /dev/null -w '%%{http_code}' https://shop.localhost:%d/nope", hp);
    o = run(a);
    CHECK(!strcmp(o, "404"), "404: [%s]", o);
    free(o);
    // cruscotto
    {   // (sull'host di amministrazione, dopo l'accesso col link monouso: curl tiene il cookie e segue il rimando)
        char link[400];
        const char* lp = sv_server_admin_link(s, NULL, link, sizeof(link)) ? strstr(link, "/.segvault/login") : NULL;
        snprintf(a, sizeof(a), "--cookie '' -L 'https://" SV_ADMIN_HOST ":%d%s'", hp, lp ? lp : "/.segvault/");
    }
    o = run(a);
    CHECK(strstr(o, "<span>HTTPS</span><span class=\"badge on\">running") && strstr(o, "HTTP/2 &middot;") && strstr(o, "href=\"/.segvault/https\""),
          "dashboard: %.200s", o);
    free(o);
    // il link HTTPS della dashboard http: lo stesso cruscotto su HTTPS, già con l'accesso (il cookie http là non vale)
    {
        char link[400], want[200];
        const char* lp = sv_server_admin_link(s, NULL, link, sizeof(link)) ? strstr(link, "/.segvault/login") : NULL;
        snprintf(a, sizeof(a), "--cookie '' -L -w '%%{url_effective} %%{http_code}\\n' -o /dev/null 'http://" SV_ADMIN_HOST ":%d%s' "
                 "-o /dev/null 'http://" SV_ADMIN_HOST ":%d/.segvault/https'", port, lp ? lp : "/.segvault/", port);
        o = run(a);
        snprintf(want, sizeof(want), "\nhttps://" SV_ADMIN_HOST ":%d/.segvault/ 200", hp);
        CHECK(strstr(o, want), "from the http dashboard to the HTTPS one, signed in: [%s]", o);
        free(o);
    }

    // P2.5: carico come "h2load -c 50 -m 32": 50 client HTTP/2 con 32 stream ciascuno, 20 000 richieste;
    // nessun 503 e meno di 100 thread nel processo (gli stream vanno al pool fisso, in memoria)
    if (sv_process_threads() > 0) {
        atomic_store(&g_thr_stop, 0);
        atomic_store(&g_thr_max, 0);
        pthread_t mon;
        pthread_create(&mon, NULL, thread_monitor, NULL);
        char cmd[1600];
        snprintf(cmd, sizeof(cmd), "cd '%s' && for c in $(seq 50); do curl -s --max-time 60 --cacert '%s' --http2 -Z --parallel-max 32 "
                 "-w '%%{http_code} %%{http_version}\\n' -o /dev/null 'https://shop.localhost:%d/index.html?[1-400]' > load.$c 2>/dev/null & done; wait; "
                 "cat load.* | sort | uniq -c; rm -f load.*", tmp, g_ca, hp);
        FILE* pp = popen(cmd, "r");
        char ob[4096];
        size_t on = pp ? fread(ob, 1, sizeof(ob) - 1, pp) : 0;
        ob[on] = 0;
        if (pp) pclose(pp);
        atomic_store(&g_thr_stop, 1);
        pthread_join(mon, NULL);
        CHECK(strstr(ob, "20000 200 2") != NULL, "20000 HTTP/2 requests on 50 connections, all 200: [%s]", ob);
        CHECK(atomic_load(&g_thr_max) < 100, "threads under load: %d", atomic_load(&g_thr_max));
    }

    // la riga segreta del ponte: sbagliata, la connessione si chiude senza rispondere
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        connect(fd, (struct sockaddr*)&sa, sizeof(sa));
        struct timeval tv = { 3, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const char* q = "SVTLS wrongsecret 6.6.6.6 1\r\nGET /api/v1/health HTTP/1.1\r\nHost: localhost\r\n\r\n";
        if (send(fd, q, strlen(q), 0)) {}
        char buf[256];
        ssize_t g = recv(fd, buf, sizeof(buf), 0);
        CHECK(g == 0, "forged TLS marker refused: %zd", g);
        close(fd);
    }
    // P3.10: la CA firma solo nomi locali; certificati al volo solo per *.localhost / *.test; cache piena = sostituzione
    if (system("openssl version >/dev/null 2>&1") == 0) {
        char cmd[3000];
        snprintf(cmd, sizeof(cmd), "openssl x509 -in '%s' -noout -text | grep -c 'DNS:localhost\\|DNS:test\\|Name Constraints: critical'", g_ca);
        o = sh_out(cmd);
        CHECK(atoi(o) == 3, "CA with critical name constraints (localhost, test): %s", o);
        free(o);
        const char* names[] = { "example.com", "shop.localhost", "api.blog.test" };
        const bool want[] = { false, true, true };
        for (int i = 0; i < 3; i++) {
            snprintf(cmd, sizeof(cmd), "cd '%s' && openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout k.pem "
                     "-subj '/CN=%s' -addext 'subjectAltName=DNS:%s' -out r.csr 2>/dev/null && openssl x509 -req -in r.csr -CA '%s' "
                     "-CAkey '%s/ca.key' -CAcreateserial -days 30 -copy_extensions copy -out c.pem 2>/dev/null && "
                     "openssl verify -CAfile '%s' c.pem >/dev/null 2>&1 && echo VERIFIED; rm -f k.pem r.csr c.pem", tmp, names[i], names[i], g_ca, certs, g_ca);
            o = sh_out(cmd);
            CHECK((strstr(o, "VERIFIED") != NULL) == want[i], "a certificate for %s signed with the CA key %s", names[i], want[i] ? "verifies" : "is rejected");
            free(o);
        }
        // 300 nomi diversi riempiono la cache (256): un nome nuovo riceve comunque il suo certificato
        snprintf(cmd, sizeof(cmd), "for i in $(seq 300); do echo | openssl s_client -connect 127.0.0.1:%d -servername r$i.localhost >/dev/null 2>&1; done; "
                 "echo | openssl s_client -connect 127.0.0.1:%d -servername fresh.localhost 2>/dev/null | openssl x509 -noout -subject; "
                 "echo | openssl s_client -connect 127.0.0.1:%d -servername r1.localhost 2>/dev/null | openssl x509 -noout -subject; "
                 "echo | openssl s_client -connect 127.0.0.1:%d -servername example.com 2>/dev/null | openssl x509 -noout -subject", hp, hp, hp, hp);
        o = sh_out(cmd);
        CHECK(strstr(o, "CN = fresh.localhost") || strstr(o, "CN=fresh.localhost"), "after 300 SNI names a new site still gets its certificate: %s", o);
        CHECK(strstr(o, "CN = r1.localhost") || strstr(o, "CN=r1.localhost"), "an evicted name gets a new certificate: %s", o);
        CHECK(strstr(o, "CN = localhost") || strstr(o, "CN=localhost\n"), "a name that is not a local site gets the localhost certificate: %s", o);
        free(o);
    }
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    // protocollo MySQL cifrato con la stessa CA (richiesta SSL del client, poi TLS)
    if (system("openssl version >/dev/null 2>&1") == 0) {
        SvServerConfig cm = { .port = 0, .quiet = true, .mysql = true, .mysql_port = 0, .cert_dir = certs };
        s = sv_server_start(&cm, err, sizeof(err));
        pthread_create(&th, NULL, run_server, s);
        CHECK(!sv_server_tls_info(s)[0], "MySQL alone loads no TLS context before the first SSL request (M1)");
        char cmd[1200];
        snprintf(cmd, sizeof(cmd), "openssl s_client -starttls mysql -connect 127.0.0.1:%d -CAfile '%s' -verify_return_error </dev/null 2>&1",
                 sv_server_mysql_port(s), g_ca);
        FILE* pp = popen(cmd, "r");
        char ob[16384];
        size_t on = pp ? fread(ob, 1, sizeof(ob) - 1, pp) : 0;
        ob[on] = 0;
        if (pp) pclose(pp);
        // OpenSSL 3.0 (Ubuntu) scrive "CN = localhost", le versioni recenti "CN=localhost"
        const char* vr = strstr(ob, "Verify return code:");
        CHECK(vr && !strncmp(vr, "Verify return code: 0 (ok)", 26) && (strstr(ob, "CN=localhost") || strstr(ob, "CN = localhost")),
              "MySQL protocol over TLS, verified: %.200s", vr ? vr : ob);
        CHECK(sv_server_tls_info(s)[0], "the first SSL request creates the TLS context");
        // il contesto TLS c'è (per MySQL) ma HTTPS è spento: il cruscotto non lo deve dare acceso (prima: "https://localhost:0")
        char link[400];
        const char* lp = sv_server_admin_link(s, NULL, link, sizeof(link)) ? strstr(link, "/.segvault/login") : NULL;
        snprintf(cmd, sizeof(cmd), "--cookie '' -L 'http://" SV_ADMIN_HOST ":%d%s'", sv_server_port(s), lp ? lp : "/.segvault/");
        char* dash = run(cmd);
        CHECK(strstr(dash, "<span>HTTPS</span><span class=\"badge\">off") && !strstr(dash, "https://localhost:0"),
              "dashboard: HTTPS off while only MySQL uses TLS");
        free(dash);
    } else {
        SvServerConfig cm = { .port = 0, .quiet = true };
        s = sv_server_start(&cm, err, sizeof(err));
        pthread_create(&th, NULL, run_server, s);
    }
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    // senza HTTP/2; la CA resta la stessa
    cfg.http2 = false;
    s = sv_server_start(&cfg, err, sizeof(err));
    pthread_create(&th, NULL, run_server, s);
    hp = sv_server_https_port(s);
    snprintf(a, sizeof(a), "-w ' %%{http_version}' https://shop.localhost:%d/", hp);
    o = run(a);
    CHECK(strstr(o, "shop home 1.1"), "--no-http2 and the same CA after a restart: [%s]", o);
    free(o);
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    db_shutdown();
    char rm[400];
    snprintf(rm, sizeof(rm), "rm -rf %s", tmp);
    // P3.10: una CA vecchia (senza name constraints) si riconosce e --renew-ca la sostituisce, tenendo la vecchia
    if (system("openssl version >/dev/null 2>&1") == 0) {
        char od[400], cmd[1200], out[2000], err2[300];
        snprintf(od, sizeof(od), "%s/oldcerts", tmp);
        mkdir(od, 0700);
        snprintf(cmd, sizeof(cmd), "cd '%s' && openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout ca.key -out ca.crt "
                 "-days 30 -subj '/CN=old CA' -addext 'basicConstraints=critical,CA:TRUE' 2>/dev/null", od);
        CHECK(system(cmd) == 0, "old-style CA prepared");
        TlsCtx* t = tls_create(od, err2, sizeof(err2));
        CHECK(t && tls_ca_unconstrained(t), "a CA without name constraints is recognised");
        tls_free(t);
        CHECK(tls_renew_ca(od, out, sizeof(out)) == 0, "--renew-ca: %s", out);
        t = tls_create(od, err2, sizeof(err2));
        CHECK(t && !tls_ca_unconstrained(t), "the renewed CA has name constraints");
        tls_free(t);
        snprintf(cmd, sizeof(cmd), "%s/ca.crt.old", od);
        struct stat st2;
        CHECK(stat(cmd, &st2) == 0, "the old CA is kept as ca.crt.old");
    }
    // --trust-ca rifiuta un percorso con apici prima di passarlo alla shell; CA non scrivibile = errore chiaro
    {
        char qd[400], out[2000], err2[300];
        snprintf(qd, sizeof(qd), "%s/it's", tmp);
        mkdir(qd, 0700);
        CHECK(tls_trust_ca(qd, out, sizeof(out)) == 1 && strstr(out, "unusual characters"), "--trust-ca refuses quotes: %s", out);
        snprintf(qd, sizeof(qd), "%s/ro", tmp);
        mkdir(qd, 0500);
        TlsCtx* t = geteuid() ? tls_create(qd, err2, sizeof(err2)) : NULL;
        CHECK(geteuid() == 0 || (!t && strstr(err2, "cannot")), "read-only certificate folder: %s", err2);
        tls_free(t);
        chmod(qd, 0700);
    }
    if (system(rm)) {}
    printf("test_tls: %d checks, %d failed\n", g_tests, g_fail);
    return g_fail ? 1 : 0;
}
