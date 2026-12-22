// Test della cattura delle email (src/server/mail.c): SMTP, archivio, MIME, pagine/API web,
// client sendmail e mail() di un php-cgi vero (se installato).
//   make test_mail && ./test_mail
#include "src/server/server.h"
#include "src/server/mail.h"
#include "src/server/fastcgi.h"
#include "src/server/tls.h"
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
#include <sys/wait.h>
#include <unistd.h>
#include "harness.h"


static int connect_to(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return -1; }
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static void wr(int fd, const char* p) {
    size_t n = strlen(p);
    while (n) { ssize_t w = send(fd, p, n, MSG_NOSIGNAL); if (w <= 0) return; p += w; n -= (size_t)w; }
}

// una risposta SMTP (anche su più righe): il codice dell'ultima
static int smtp_reply(int fd, char* last, size_t n) {
    // un byte alla volta: con il pipelining le risposte successive restano nel socket
    char line[1024];
    for (;;) {
        size_t k = 0;
        for (;;) {
            char ch;
            if (recv(fd, &ch, 1, 0) != 1) return -1;
            if (k + 1 < sizeof(line)) line[k++] = ch;
            if (ch == '\n') break;
        }
        line[k] = 0;
        if (k >= 4 && line[3] == ' ') {
            line[strcspn(line, "\r\n")] = 0;
            if (last) snprintf(last, n, "%.500s", line);
            return atoi(line);
        }
    }
}

static int cmd(int fd, const char* c, char* last, size_t n) { wr(fd, c); return smtp_reply(fd, last, n); }

typedef struct { int status; char head[8192]; char* body; size_t len; } Resp;

// pagine di amministrazione: su SV_ADMIN_HOST con il cookie di sessione del server in prova (adm_use dopo ogni avvio;
// l'accesso col link monouso alla prima richiesta). Senza host esplicito http_host va lì, e nelle modifiche manda
// Origin e X-SegVault-Admin come la pagina della posta (se extra non ha già un Origin)
static SvServer* g_adm_srv;
static char g_adm_cookie[256];
static void adm_use(SvServer* s) { g_adm_srv = s; g_adm_cookie[0] = '\0'; }
static Resp http_raw(int port, const char* host, const char* method, const char* path, const char* extra);
static void adm_login(int port) {
    char link[400], path[400], hh[100];
    if (!g_adm_srv || !sv_server_admin_link(g_adm_srv, NULL, link, sizeof(link))) return;
    const char* p = strstr(link, "/.segvault/login");
    snprintf(path, sizeof(path), "%s", p ? p : "/");
    snprintf(hh, sizeof(hh), SV_ADMIN_HOST ":%d", port);
    Resp r = http_raw(port, hh, "GET", path, NULL);
    const char* c = strstr(r.head, "sv_admin=");
    if (c) { size_t l = strcspn(c, ";\r\n"); snprintf(g_adm_cookie, sizeof(g_adm_cookie), "%.*s", (int)l, c); }
    free(r.body);
}
static Resp http_host(int port, const char* host, const char* method, const char* path, const char* extra) {
    if (host) return http_raw(port, host, method, path, extra);
    if (!g_adm_cookie[0]) adm_login(port);
    char hh[100], ex[1500];
    snprintf(hh, sizeof(hh), SV_ADMIN_HOST ":%d", port);
    bool mod = strcmp(method, "GET") && strcmp(method, "HEAD") && !(extra && strstr(extra, "Origin:"));
    snprintf(ex, sizeof(ex), "Cookie: %s\r\n%s%s%s%s", g_adm_cookie, mod ? "Origin: http://" : "", mod ? hh : "",
             mod ? "\r\nX-SegVault-Admin: 1\r\nSec-Fetch-Site: same-origin\r\n" : "", extra ? extra : "");
    return http_raw(port, hh, method, path, ex);
}
static Resp http_raw(int port, const char* host, const char* method, const char* path, const char* extra) {
    Resp r = {0};
    int fd = connect_to(port);
    char q[4096], h[300];
    snprintf(h, sizeof(h), "%s", host);
    snprintf(q, sizeof(q), "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n%s\r\n", method, path, h, extra ? extra : "");
    wr(fd, q);
    size_t cap = 4 << 20, have = 0;
    char* buf = malloc(cap);
    for (;;) { ssize_t g = recv(fd, buf + have, cap - 1 - have, 0); if (g <= 0) break; have += (size_t)g; }
    buf[have] = 0;
    close(fd);
    char* he = strstr(buf, "\r\n\r\n");
    r.status = atoi(buf + 9);
    if (he) {
        snprintf(r.head, sizeof(r.head), "%.*s", (int)(he - buf), buf);
        r.len = have - (size_t)(he + 4 - buf);
        r.body = malloc(r.len + 1);
        memcpy(r.body, he + 4, r.len);
        r.body[r.len] = 0;
    } else { r.body = strdup(""); }
    free(buf);
    return r;
}

static Resp http(int port, const char* method, const char* path, const char* extra) { return http_host(port, NULL, method, path, extra); }
static bool has(const Resp* r, const char* s) { return r->body && strstr(r->body, s); }

static void* run_server(void* s) { sv_server_run((SvServer*)s); return NULL; }

// ── un server SMTP vero finto per l'inoltro (P4.14): una connessione, annota il dialogo ──
typedef struct {
    int lfd, port, mode;                // mode 0: in chiaro (STARTTLS se starttls), 2: TLS subito
    bool starttls;
    TlsCtx* tls;
    TlsConn* tc;
    int fd;
    char in[8192];
    size_t len, pos;
    char log[65536];
} Sink;
static void sink_log(Sink* k, const char* s) { size_t l = strlen(k->log); snprintf(k->log + l, sizeof(k->log) - l, "%s", s); }
static void sink_send(Sink* k, const char* s) { if (k->tc) tls_write(k->tc, s, strlen(s)); else wr(k->fd, s); }
static bool sink_line(Sink* k, char* out, size_t n) {
    size_t l = 0;
    for (;;) {
        if (k->pos == k->len) {
            int g = k->tc ? tls_read(k->tc, k->in, (int)sizeof(k->in)) : (int)recv(k->fd, k->in, sizeof(k->in), 0);
            if (g <= 0) return false;
            k->len = (size_t)g;
            k->pos = 0;
        }
        char c = k->in[k->pos++];
        if (c == '\n') { if (l && out[l - 1] == '\r') l--; out[l] = 0; return true; }
        if (l + 1 < n) out[l++] = c;
    }
}
static void* sink_main(void* a) {
    Sink* k = a;
    k->fd = accept(k->lfd, NULL, NULL);
    if (k->fd < 0) return NULL;
    if (k->mode == 2) { k->tc = tls_accept(k->tls, k->fd); sink_log(k, k->tc ? "[tls]\n" : "[tls failed]\n"); if (!k->tc) { close(k->fd); return NULL; } }
    sink_send(k, "220 sink ready\r\n");
    char line[2048];
    while (sink_line(k, line, sizeof(line))) {
        sink_log(k, line);
        sink_log(k, "\n");
        if (!strncmp(line, "EHLO", 4)) sink_send(k, k->starttls && !k->tc ? "250-sink\r\n250-STARTTLS\r\n250 AUTH LOGIN PLAIN\r\n" : "250-sink\r\n250 AUTH LOGIN PLAIN\r\n");
        else if (!strcmp(line, "STARTTLS")) {
            sink_send(k, "220 go ahead\r\n");
            k->tc = tls_accept(k->tls, k->fd);
            k->len = k->pos = 0;
            sink_log(k, k->tc ? "[tls]\n" : "[tls failed]\n");
            if (!k->tc) break;
        }
        else if (!strncmp(line, "AUTH PLAIN ", 11)) sink_send(k, !strcmp(line + 11, "AHVzZXIAcGE6c3M=") ? "235 ok\r\n" : "535 bad credentials\r\n");   // "\0user\0pa:ss"
        else if (!strncmp(line, "MAIL FROM:", 10)) sink_send(k, "250 ok\r\n");
        else if (!strncmp(line, "RCPT TO:", 8)) sink_send(k, strstr(line, "nobody@") ? "550 no such user\r\n" : "250 ok\r\n");
        else if (!strcmp(line, "DATA")) {
            sink_send(k, "354 go\r\n");
            while (sink_line(k, line, sizeof(line)) && strcmp(line, ".")) { sink_log(k, "D:"); sink_log(k, line); sink_log(k, "\n"); }
            sink_send(k, "250 queued\r\n");
        }
        else if (!strcmp(line, "QUIT")) { sink_send(k, "221 bye\r\n"); break; }
        else sink_send(k, "500 what\r\n");
    }
    tls_close(k->tc);
    k->tc = NULL;
    close(k->fd);
    return NULL;
}
static void sink_open(Sink* k, int mode, bool starttls, TlsCtx* t) {
    memset(k, 0, sizeof(*k));
    k->mode = mode;
    k->starttls = starttls;
    k->tls = t;
    k->lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    if (bind(k->lfd, (struct sockaddr*)&a, sizeof(a)) || listen(k->lfd, 4) || getsockname(k->lfd, (struct sockaddr*)&a, &al)) k->port = 0;
    else k->port = ntohs(a.sin_port);
}
// inoltro del messaggio 1 di ks attraverso url; status e JSON della risposta
static int relay_try(MailStore* ks, Sink* k, const char* url, const char* ca, const char* to, char* resp, size_t rn) {
    char e[300] = "";
    if (!mail_set_relay(ks, url, ca, e, sizeof(e))) { snprintf(resp, rn, "config: %s", e); close(k->lfd); return -1; }
    pthread_t t;
    pthread_create(&t, NULL, sink_main, k);
    JsonBuf out = {0};
    const char* ct;
    const char* xh;
    char q[300];
    snprintf(q, sizeof(q), "to=%s", to);
    int st = mail_web(ks, "POST", "/api/messages/1/release", q, &out, &ct, &xh);
    if (k->fd <= 0) { int c = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)k->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        if (connect(c, (struct sockaddr*)&a, sizeof(a))) {} close(c); }   // (la connessione non è mai arrivata: si sblocca accept)
    pthread_join(t, NULL);
    close(k->lfd);
    snprintf(resp, rn, "%.*s", (int)out.len, out.data ? out.data : "");
    free(out.data);
    return st;
}

static const char* MULTI =
    "From: =?UTF-8?B?QW5uYSBSb3NzaQ==?= <anna@example.com>\r\n"
    "To: Bob <bob@example.com>\r\n"
    "Cc: carla@example.com\r\n"
    "Subject: =?UTF-8?Q?Conferma_ordine_n=C2=B0_42?= =?UTF-8?B?IOKclA==?=\r\n"
    "Date: Fri, 13 Nov 2026 10:00:00 +0100\r\n"
    "Message-ID: <abc@example.com>\r\n"
    "MIME-Version: 1.0\r\n"
    "Content-Type: multipart/mixed; boundary=\"OUT\"\r\n"
    "\r\n"
    "preamble\r\n"
    "--OUT\r\n"
    "Content-Type: multipart/alternative;\r\n"
    "  boundary=IN\r\n"
    "\r\n"
    "--IN\r\n"
    "Content-Type: text/plain; charset=iso-8859-1\r\n"
    "Content-Transfer-Encoding: quoted-printable\r\n"
    "\r\n"
    "Caff=E8 pronto: riga lunga che va a capo =\r\n"
    "qui.\r\n"
    ".punto iniziale\r\n"
    "--IN\r\n"
    "Content-Type: text/html; charset=utf-8\r\n"
    "\r\n"
    "<p>Ciao <b>Bob</b><script>alert(1)</script></p>\r\n"
    "--IN--\r\n"
    "--OUT\r\n"
    "Content-Type: application/pdf; name=\"fattura.pdf\"\r\n"
    "Content-Disposition: attachment; filename*=utf-8''fattura%20n%C2%B042.pdf\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "\r\n"
    "JVBERi0xLjQK\r\n"
    "--OUT--\r\n";

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "--sendmail")) return mail_sendmail_main(atoi(argv[2]), argc - 3, argv + 3);
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    char self[1024];
    ssize_t sl = readlink("/proc/self/exe", self, sizeof(self) - 1);
    self[sl > 0 ? sl : 0] = 0;

    char tmp[] = "/tmp/sv_mail_XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    char data[300], www[300], mdir[300];
    snprintf(data, sizeof(data), "%s/data", tmp);
    snprintf(www, sizeof(www), "%s/www", tmp);
    snprintf(mdir, sizeof(mdir), "%s/mail", tmp);
    mkdir(data, 0755);
    mkdir(www, 0755);
    if (!db_init(data)) { printf("db_init failed\n"); return 1; }

    SvServerConfig cfg = { .port = 0, .quiet = true, .mail = true, .mail_port = 0, .mail_dir = mdir, .static_dir = www };
    char err[300];
    SvServer* s = sv_server_start(&cfg, err, sizeof(err));
    adm_use(s);
    if (!s) { printf("server: %s\n", err); return 1; }
    pthread_t th;
    pthread_create(&th, NULL, run_server, s);
    int port = sv_server_port(s), mport = sv_server_mail_port(s);
    CHECK(mport > 0, "mail port: %d", mport);
    char last[512];

    // ── dialogo SMTP ──
    int fd = connect_to(mport);
    CHECK(smtp_reply(fd, last, sizeof(last)) == 220, "greeting: %s", last);
    CHECK(cmd(fd, "EHLO app.local\r\n", last, sizeof(last)) == 250, "EHLO: %s", last);
    CHECK(cmd(fd, "RCPT TO:<x@y>\r\n", last, sizeof(last)) == 503, "RCPT before MAIL: %s", last);
    CHECK(cmd(fd, "AUTH LOGIN\r\n", last, sizeof(last)) == 334, "AUTH LOGIN: %s", last);
    CHECK(cmd(fd, "dXNlcg==\r\n", last, sizeof(last)) == 334, "user: %s", last);
    CHECK(cmd(fd, "cGFzcw==\r\n", last, sizeof(last)) == 235, "any password accepted: %s", last);
    CHECK(cmd(fd, "MAIL FROM:<anna@example.com> SIZE=1000\r\n", last, sizeof(last)) == 250, "MAIL: %s", last);
    CHECK(cmd(fd, "RCPT TO:<bob@example.com>\r\n", last, sizeof(last)) == 250, "RCPT: %s", last);
    CHECK(cmd(fd, "RCPT TO:<carla@example.com>\r\n", last, sizeof(last)) == 250, "RCPT 2: %s", last);
    CHECK(cmd(fd, "RCPT TO:<segreto@example.com>\r\n", last, sizeof(last)) == 250, "RCPT bcc: %s", last);
    CHECK(cmd(fd, "DATA\r\n", last, sizeof(last)) == 354, "DATA: %s", last);
    // il client raddoppia il punto iniziale ("..punto" diventa ".punto" nel messaggio)
    char* stuffed = malloc(strlen(MULTI) * 2);
    strcpy(stuffed, MULTI);
    char* dp = strstr(stuffed, ".punto");
    memmove(dp + 1, dp, strlen(dp) + 1);
    dp[0] = '.';
    wr(fd, stuffed);
    free(stuffed);
    CHECK(cmd(fd, ".\r\n", last, sizeof(last)) == 250 && strstr(last, "queued as 1"), "end of DATA: %s", last);
    // pipelining: un secondo messaggio con i comandi mandati insieme
    wr(fd, "RSET\r\nMAIL FROM:<noreply@shop.test>\r\nRCPT TO:<zed@example.com>\r\nDATA\r\n");
    CHECK(smtp_reply(fd, last, sizeof(last)) == 250, "RSET: %s", last);
    CHECK(smtp_reply(fd, last, sizeof(last)) == 250, "MAIL pipelined: %s", last);
    CHECK(smtp_reply(fd, last, sizeof(last)) == 250, "RCPT pipelined: %s", last);
    CHECK(smtp_reply(fd, last, sizeof(last)) == 354, "DATA pipelined: %s", last);
    CHECK(cmd(fd, "Subject: Reset password\r\nFrom: Shop <noreply@shop.test>\r\n\r\nLink: http://shop.test/reset?t=1\r\n.\r\n", last, sizeof(last)) == 250, "msg 2: %s", last);
    CHECK(cmd(fd, "STARTTLS\r\n", last, sizeof(last)) == 454, "STARTTLS refused: %s", last);
    CHECK(cmd(fd, "QUIT\r\n", last, sizeof(last)) == 221, "QUIT: %s", last);
    close(fd);
    CHECK(sv_server_mail_count(s) == 2, "count: %d", sv_server_mail_count(s));

    // P4.14: flusso di eventi della pagina della posta: un evento entro 100 ms dalla fine di DATA
    {
        int ev = connect_to(port);
        if (!g_adm_cookie[0]) adm_login(port);
        char evq[600];
        snprintf(evq, sizeof(evq), "GET /.segvault/mail/api/events HTTP/1.1\r\nHost: " SV_ADMIN_HOST ":%d\r\nCookie: %s\r\nAccept: text/event-stream\r\n\r\n", port, g_adm_cookie);
        wr(ev, evq);
        char hb[1024] = "";
        size_t hl = 0;
        while (hl < sizeof(hb) - 1 && !strstr(hb, "retry: 2000\n\n")) {
            ssize_t g = recv(ev, hb + hl, sizeof(hb) - 1 - hl, 0);
            if (g <= 0) break;
            hl += (size_t)g; hb[hl] = 0;
        }
        CHECK(strstr(hb, "200 OK") && strstr(hb, "text/event-stream"), "event stream opens: %.120s", hb);
        int sf = connect_to(mport);
        smtp_reply(sf, last, sizeof(last));
        cmd(sf, "HELO x\r\n", last, sizeof(last));
        cmd(sf, "MAIL FROM:<a@x>\r\n", last, sizeof(last));
        cmd(sf, "RCPT TO:<b@x>\r\n", last, sizeof(last));
        cmd(sf, "DATA\r\n", last, sizeof(last));
        wr(sf, "Subject: live\r\n\r\nhi\r\n.\r\n");
        struct timeval t0, t1;
        gettimeofday(&t0, NULL);
        smtp_reply(sf, last, sizeof(last));
        char eb[256] = "";
        ssize_t g = recv(ev, eb, sizeof(eb) - 1, 0);
        gettimeofday(&t1, NULL);
        if (g > 0) eb[g] = 0;
        double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_usec - t0.tv_usec) / 1e3;
        CHECK(g > 0 && strstr(eb, "data: {\"total\":3") && ms < 100, "event within 100 ms of DATA: %.0f ms %s", ms, eb);
        cmd(sf, "QUIT\r\n", last, sizeof(last));
        close(sf);
        close(ev);
        Resp d = http(port, "DELETE", "/.segvault/mail/api/messages/3", NULL);   // torna a 2 messaggi per i controlli sotto
        CHECK(d.status == 200, "delete the live message: %d %s", d.status, d.body);
        free(d.body);
    }

    // ── API ──
    Resp r = http(port, "GET", "/.segvault/mail/api/messages", NULL);
    CHECK(r.status == 200 && has(&r, "\"total\":2") && strstr(r.body, "Reset password") < strstr(r.body, "Conferma"),
          "list, newest first: %d %s", r.status, r.body);
    CHECK(has(&r, "\"subject\":\"Conferma ordine n\xc2\xb0 42 \xe2\x9c\x94\"") && has(&r, "Anna Rossi <anna@example.com>"),
          "RFC 2047 subject and from: %s", r.body);
    CHECK(has(&r, "bob@example.com, carla@example.com, segreto@example.com"), "envelope recipients (Bcc too): %s", r.body);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/api/messages?to=zed", NULL);
    CHECK(has(&r, "Reset password") && !has(&r, "Conferma"), "filter to=: %s", r.body);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/api/messages?subject=ORDINE", NULL);
    CHECK(has(&r, "Conferma") && !has(&r, "Reset"), "filter subject= (case-insensitive): %s", r.body);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/api/messages/latest", NULL);
    CHECK(r.status == 200 && has(&r, "http://shop.test/reset?t=1"), "latest + text body: %s", r.body);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/api/messages/1", NULL);
    CHECK(r.status == 200 && has(&r, "\"text\":\"Caff\xc3\xa8 pronto: riga lunga che va a capo qui.\\r\\n.punto iniziale\""),
          "QP + latin1 + dot-stuffing: %s", r.body);
    CHECK(has(&r, "<p>Ciao <b>Bob</b>") && has(&r, "\"cc\":\"carla@example.com\"") && has(&r, "\"message_id\":\"<abc@example.com>\""),
          "html, cc, message id: %s", r.body);
    CHECK(has(&r, "{\"name\":\"fattura n\xc2\xb0" "42.pdf\",\"type\":\"application/pdf\",\"size\":9}"), "attachment (RFC 2231 name, base64 size): %s", r.body);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/1.html", NULL);
    CHECK(r.status == 200 && has(&r, "<b>Bob</b>") && strcasestr(r.head, "Content-Security-Policy: sandbox"), "html part sandboxed: %s", r.head);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/1/att/0", NULL);
    CHECK(r.status == 200 && r.len == 9 && !memcmp(r.body, "%PDF-1.4\n", 9) && strcasestr(r.head, "attachment"), "attachment download: %d %zu", r.status, r.len);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/1.eml", NULL);
    CHECK(r.status == 200 && has(&r, "X-SegVault-Rcpt: bob@example.com") && has(&r, "\r\n.punto iniziale"), "raw .eml: %d", r.status);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/", NULL);
    CHECK(r.status == 200 && has(&r, "SegVault Mail") && has(&r, "api/messages") && has(&r, "id=\"site\""), "mail page: %d", r.status);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail", NULL);
    CHECK(r.status == 301, "redirect to the folder: %d", r.status);
    free(r.body);
    // la posta solo con un Host locale (DNS rebinding) e non sugli host dei siti (codice di terzi della stessa origine)
    {
        char shop[400], hh[100];
        snprintf(shop, sizeof(shop), "%s/shop", www);
        mkdir(shop, 0755);
        snprintf(hh, sizeof(hh), "evil.example.com:%d", port);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages", NULL);
        CHECK(!has(&r, "\"total\"") && !has(&r, "Reset password"), "mail API refused to a non-local Host (DNS rebinding): %d %.100s", r.status, r.body);
        free(r.body);
        r = http_host(port, hh, "GET", "/.segvault/", NULL);
        CHECK(!has(&r, "Mail catcher"), "dashboard refused to a non-local Host: %d", r.status);
        free(r.body);
        snprintf(hh, sizeof(hh), "shop.localhost:%d", port);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages", NULL);
        CHECK(!has(&r, "\"total\"") && !has(&r, "Reset password"), "mail API refused on a site's host: %d %.100s", r.status, r.body);
        free(r.body);
        r = http_host(port, hh, "POST", "/.segvault/mail/api/messages/1/release", "Content-Length: 0\r\n");
        CHECK(!has(&r, "relay") || r.status == 404, "release refused on a site's host: %d %.100s", r.status, r.body);
        free(r.body);
        // le vecchie URL (localhost, 127.0.0.1): un rimando all'origine delle pagine di amministrazione, mai dati
        snprintf(hh, sizeof(hh), "127.0.0.1:%d", port);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages", NULL);
        CHECK(r.status == 302 && strstr(r.head, "Location: http://" SV_ADMIN_HOST) && !has(&r, "\"total\""), "old mail URL on 127.0.0.1 redirects: %d %.200s", r.status, r.head);
        free(r.body);
        snprintf(hh, sizeof(hh), "localhost:%d", port);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages?to=x", NULL);
        CHECK(r.status == 302 && strstr(r.head, "/.segvault/mail/api/messages?to=x") && !has(&r, "Reset password"), "old mail URL on localhost redirects: %d %.200s", r.status, r.head);
        free(r.body);
        // sull'host di amministrazione: senza cookie niente (nemmeno le letture), con un cookie falso nemmeno
        snprintf(hh, sizeof(hh), SV_ADMIN_HOST ":%d", port);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages", NULL);
        CHECK(r.status == 401 && !has(&r, "\"total\""), "admin host without the session cookie: %d", r.status);
        free(r.body);
        char forged[200];
        snprintf(forged, sizeof(forged), "Cookie: sv_admin=1.9999999999.00112233445566778899aabbccddeeff.%064d\r\n", 0);
        r = http_host(port, hh, "GET", "/.segvault/mail/api/messages", forged);
        CHECK(r.status == 401, "forged session cookie refused: %d", r.status);
        free(r.body);
        // la pagina "Sign in" dice dove cliccare nell'app; senza segreto (modalità aperta) un pulsante basta, ma solo
        // dalla stessa origine (un sito di *.localhost non entra con un form)
        r = http_host(port, hh, "GET", "/.segvault/mail/", NULL);
        CHECK(r.status == 401 && has(&r, "Admin pages") && has(&r, "action=\"/.segvault/login\"") && !has(&r, "name=\"password\""),
              "sign-in page without a secret: a button, and where the app opens it: %d %.300s", r.status, r.body);
        // con no-referrer il browser manda "Origin: null" dal modulo (POST da navigazione) e l'accesso falliva sempre
        CHECK(strstr(r.head, "Referrer-Policy: same-origin") && !strstr(r.head, "no-referrer"), "sign-in page keeps its Origin: %.400s", r.head);
        free(r.body);
        char fx[400];
        snprintf(fx, sizeof(fx), "Origin: http://evil.localhost:%d\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 0\r\n", port);
        r = http_host(port, hh, "POST", "/.segvault/login", fx);
        CHECK(r.status == 403 && !strstr(r.head, "sv_admin="), "sign-in form from another origin refused: %d", r.status);
        free(r.body);
        snprintf(fx, sizeof(fx), "Origin: http://%s\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 0\r\n", hh);
        r = http_host(port, hh, "POST", "/.segvault/login", fx);
        CHECK(r.status == 303 && strstr(r.head, "sv_admin=") && strstr(r.head, "Location: /.segvault/"), "sign-in button without a secret: %d %.200s", r.status, r.head);
        free(r.body);
        // il link monouso: una volta sola; il cookie è HttpOnly, SameSite=Strict, solo di questo host
        char link[400];
        CHECK(sv_server_admin_link(s, "/.segvault/mail/", link, sizeof(link)), "admin link");
        const char* lp = strstr(link, "/.segvault/login");
        r = http_host(port, hh, "GET", lp ? lp : "/", NULL);
        CHECK(r.status == 303 && strstr(r.head, "HttpOnly") && strstr(r.head, "SameSite=Strict") && !strstr(r.head, "Domain=") &&
              strstr(r.head, "Location: /.segvault/mail/"), "login link sets the session cookie: %d %.300s", r.status, r.head);
        free(r.body);
        r = http_host(port, hh, "GET", lp ? lp : "/", NULL);
        CHECK(r.status == 403, "login link works only once: %d", r.status);
        free(r.body);
        // arrivati da un altro sito (Sec-Fetch-Site) niente 303 ma una pagina che si ricarica da sé, così Chrome manda
        // il cookie Strict; un next con caratteri di markup torna a /.segvault/
        CHECK(sv_server_admin_link(s, "/.segvault/mail/?id=1", link, sizeof(link)), "admin link with an id");
        lp = strstr(link, "/.segvault/login");
        r = http_host(port, hh, "GET", lp ? lp : "/", "Sec-Fetch-Site: cross-site\r\n");
        CHECK(r.status == 200 && strstr(r.head, "sv_admin=") && strstr(r.head, "SameSite=Strict") && !strstr(r.head, "Location:") &&
              strstr(r.body, "http-equiv=\"refresh\" content=\"0;url=/.segvault/mail/?id=1\""), "login after a cross-site hop: %d %.300s", r.status, r.body);
        free(r.body);
        CHECK(sv_server_admin_link(s, "/.segvault/x%22%3E%3Cb%3E", link, sizeof(link)), "admin link with markup");
        lp = strstr(link, "/.segvault/login");
        r = http_host(port, hh, "GET", lp ? lp : "/", "Sec-Fetch-Site: same-site\r\n");
        CHECK(r.status == 200 && !strstr(r.body, "<b>") && strstr(r.body, "url=/.segvault/\""), "markup in next dropped: %d %.300s", r.status, r.body);
        free(r.body);
        // una modifica senza X-SegVault-Admin, o con Sec-Fetch-Site di un altro sito: rifiutata anche col cookie
        char ex[600];
        snprintf(ex, sizeof(ex), "Cookie: %s\r\nOrigin: http://%s\r\nContent-Length: 0\r\n", g_adm_cookie, hh);
        r = http_host(port, hh, "POST", "/.segvault/mail/api/messages/1/release", ex);
        CHECK(r.status == 403, "change without X-SegVault-Admin refused: %d", r.status);
        free(r.body);
        snprintf(ex, sizeof(ex), "Cookie: %s\r\nOrigin: http://%s\r\nX-SegVault-Admin: 1\r\nSec-Fetch-Site: same-site\r\n", g_adm_cookie, hh);
        r = http_host(port, hh, "DELETE", "/.segvault/mail/api/messages/1", ex);
        CHECK(r.status == 403 && sv_server_mail_count(s) == 2, "change from another site of *.localhost refused: %d", r.status);
        free(r.body);
        r = http(port, "GET", "/.segvault/mail/api/messages", NULL);
        CHECK(r.status == 200 && has(&r, "\"total\"") && strstr(r.head, "X-Frame-Options: SAMEORIGIN") && strstr(r.head, "Cache-Control: no-store"),
              "mail API with the session: %d %.200s", r.status, r.head);
        free(r.body);
        // il link HTTPS della dashboard: senza HTTPS acceso un 404 che lo dice, senza sessione la pagina di accesso
        r = http(port, "GET", "/.segvault/https", NULL);
        CHECK(r.status == 404 && has(&r, "HTTPS is off"), "admin over HTTPS with HTTPS off: %d %.200s", r.status, r.body);
        free(r.body);
        r = http_host(port, hh, "GET", "/.segvault/https", NULL);
        CHECK(r.status == 401 && !strstr(r.head, "Location:"), "admin over HTTPS needs the session: %d", r.status);
    }
    free(r.body);
    r = http(port, "GET", "/.segvault/", NULL);
    CHECK(has(&r, "Mail catcher") && has(&r, "2 messages"), "dashboard card: %s", r.body);
    free(r.body);
    r = http(port, "DELETE", "/.segvault/mail/api/messages/2", "Origin: http://evil.example\r\n");
    CHECK(r.status == 403, "delete from another site refused: %d", r.status);
    free(r.body);
    r = http(port, "DELETE", "/.segvault/mail/api/messages/2", NULL);
    CHECK(r.status == 200 && sv_server_mail_count(s) == 1, "delete one: %d", r.status);
    free(r.body);
    r = http(port, "GET", "/.segvault/mail/api/messages/2", NULL);
    CHECK(r.status == 404, "deleted message gone: %d", r.status);
    free(r.body);

    // ── client sendmail (come lo chiama PHP: messaggio su stdin, destinatari dalle intestazioni) ──
    {
        int pfd[2];
        if (pipe(pfd)) return 1;
        pid_t pid = fork();
        if (pid == 0) {
            dup2(pfd[0], 0);
            close(pfd[1]);
            char sd[400];                       // P4.14: la cartella di lavoro (quella dello script) sceglie la casella
            snprintf(sd, sizeof(sd), "%s/shop", www);
            if (chdir(sd)) _exit(126);
            char ps[16];
            snprintf(ps, sizeof(ps), "%d", mport);
            execl(self, self, "--sendmail", ps, "-t", "-i", (char*)NULL);
            _exit(127);
        }
        close(pfd[0]);
        const char* m = "To: dan@example.com\nBcc: hidden@example.com\nSubject: Da sendmail\nFrom: app@example.com\n\nRiga uno\n.riga col punto\n";
        if (write(pfd[1], m, strlen(m))) {}
        close(pfd[1]);
        int st;
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "sendmail exit: %d", st);
        r = http(port, "GET", "/.segvault/mail/api/messages/latest", NULL);
        CHECK(has(&r, "Da sendmail") && has(&r, "dan@example.com, hidden@example.com") && has(&r, "Riga uno\\r\\n.riga col punto") &&
              !has(&r, "Bcc:"), "sendmail delivery: %s", r.body);
        CHECK(has(&r, "\"site\":\"shop\"") && !has(&r, "X-SegVault-Dir"), "sendmail from the site folder -> mailbox shop: %s", r.body);
        free(r.body);
        r = http(port, "GET", "/.segvault/mail/api/messages?site=SHOP", NULL);
        CHECK(has(&r, "Da sendmail") && !has(&r, "Reset password"), "filter site= (case-insensitive): %s", r.body);
        free(r.body);
        r = http(port, "GET", "/.segvault/mail/api/messages?site=user", NULL);
        CHECK(has(&r, "Conferma ordine") && !has(&r, "Da sendmail"), "AUTH LOGIN user -> mailbox: %s", r.body);
        free(r.body);
    }

    // ── riavvio: i messaggi restano ──
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);
    s = sv_server_start(&cfg, err, sizeof(err));
    adm_use(s);
    pthread_create(&th, NULL, run_server, s);
    port = sv_server_port(s);
    mport = sv_server_mail_port(s);
    CHECK(sv_server_mail_count(s) == 2, "messages kept after restart: %d", sv_server_mail_count(s));
    r = http(port, "GET", "/.segvault/mail/api/messages", NULL);
    CHECK(has(&r, "Conferma ordine") && has(&r, "Da sendmail"), "summaries reloaded: %s", r.body);
    free(r.body);
    r = http(port, "DELETE", "/.segvault/mail/api/messages", NULL);
    CHECK(r.status == 200 && sv_server_mail_count(s) == 0, "delete all: %d", r.status);
    free(r.body);
    {   // P4.14: il nome utente di SMTP AUTH è la casella (PLAIN in una riga e su richiesta, LOGIN in una riga)
        const char* auth[] = { "AUTH PLAIN AEJsb2cuU2l0ZQBwdw==\r\n", "AUTH PLAIN\r\n", "AUTH LOGIN c2hvcA==\r\n" };   // "\0Blog.Site\0pw", "shop"
        for (int i = 0; i < 3; i++) {
            int fd2 = connect_to(mport);
            char l2[512];
            smtp_reply(fd2, l2, sizeof(l2));
            cmd(fd2, "EHLO t\r\n", l2, sizeof(l2));
            int c = cmd(fd2, auth[i], l2, sizeof(l2));
            if (i == 1 && c == 334) c = cmd(fd2, "AEJsb2cuU2l0ZQBwdw==\r\n", l2, sizeof(l2));
            if (i == 2 && c == 334) c = cmd(fd2, "cHc=\r\n", l2, sizeof(l2));
            CHECK(c == 235, "AUTH %d: %s", i, l2);
            char sj[64];
            snprintf(sj, sizeof(sj), "Subject: box %d\r\n\r\nx\r\n.\r\n", i);
            CHECK(cmd(fd2, "MAIL FROM:<a@x.test>\r\n", l2, sizeof(l2)) == 250 && cmd(fd2, "RCPT TO:<b@x.test>\r\n", l2, sizeof(l2)) == 250 &&
                  cmd(fd2, "DATA\r\n", l2, sizeof(l2)) == 354 && cmd(fd2, sj, l2, sizeof(l2)) == 250, "box %d: %s", i, l2);
            cmd(fd2, "QUIT\r\n", l2, sizeof(l2));
            close(fd2);
        }
        r = http(port, "GET", "/.segvault/mail/api/messages?site=blog.site", NULL);
        CHECK(has(&r, "box 0") && has(&r, "box 1") && !has(&r, "box 2"), "AUTH PLAIN -> mailbox blog.site: %s", r.body);
        free(r.body);
        SvMailItem it[8];
        int ni = sv_server_mail_recent(s, it, 8);
        CHECK(ni == 3 && !strcmp(it[0].subject, "box 2") && !strcmp(it[0].site, "shop") && !strcmp(it[2].site, "blog.site") &&
              it[0].id > it[2].id, "recent for the panel: %d %s/%s", ni, ni ? it[0].subject : "", ni ? it[0].site : "");
        r = http(port, "DELETE", "/.segvault/mail/api/messages", NULL);
        free(r.body);
    }
    {   // P3.11: 70 allegati in un messaggio (con att[64] gli ultimi 6 sparivano dall'elenco e non si scaricavano)
        int fd2 = connect_to(mport);
        char last2[512];
        CHECK(smtp_reply(fd2, last2, sizeof(last2)) == 220, "greeting 2: %s", last2);
        CHECK(cmd(fd2, "HELO t\r\n", last2, sizeof(last2)) == 250 && cmd(fd2, "MAIL FROM:<a@x.test>\r\n", last2, sizeof(last2)) == 250 &&
              cmd(fd2, "RCPT TO:<b@x.test>\r\n", last2, sizeof(last2)) == 250 && cmd(fd2, "DATA\r\n", last2, sizeof(last2)) == 354, "envelope: %s", last2);
        wr(fd2, "Subject: many\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=B\r\n\r\n");
        for (int i = 0; i < 70; i++) {
            char part[200];
            snprintf(part, sizeof(part), "--B\r\nContent-Type: text/csv\r\nContent-Disposition: attachment; filename=\"f%02d.csv\"\r\n\r\nn,%d\r\n", i, i);
            wr(fd2, part);
        }
        CHECK(cmd(fd2, "--B--\r\n.\r\n", last2, sizeof(last2)) == 250, "70 attachments queued: %s", last2);
        cmd(fd2, "QUIT\r\n", last2, sizeof(last2));
        close(fd2);
        r = http(port, "GET", "/.segvault/mail/api/messages/latest", NULL);
        CHECK(r.status == 200 && has(&r, "\"name\":\"f69.csv\""), "70th attachment listed: %.200s", r.body);
        int id = 0;
        const char* ip = r.body ? strstr(r.body, "\"id\":") : NULL;
        if (ip) id = atoi(ip + 5);
        free(r.body);
        char url[80];
        snprintf(url, sizeof(url), "/.segvault/mail/%d/att/69", id);
        r = http(port, "GET", url, NULL);
        CHECK(r.status == 200 && r.len == 4 && !memcmp(r.body, "n,69", 4), "70th attachment download: %d %s [%.40s]", r.status, url, r.body ? r.body : "");
        free(r.body);
    }
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    // ── mail() di un php-cgi vero ──
    char php[1024];
    if (fcgi_find_php_cgi(php, sizeof(php))) {
        FILE* f;
        char p[400];
        snprintf(p, sizeof(p), "%s/send.php", www);
        f = fopen(p, "w");
        fputs("<?php $ok = mail('eve@example.com', 'Benvenuta', \"Ciao Eve\\nsecondo rigo\", 'From: site@example.com'); echo $ok ? 'sent' : 'failed';", f);
        fclose(f);
        snprintf(p, sizeof(p), "%s/shop/index.php", www);
        f = fopen(p, "w");
        fputs("<?php echo mail('gil@example.com', 'Dal negozio', 'ciao') ? 'sent' : 'failed';", f);
        fclose(f);
        SvServerConfig c2 = cfg;
        c2.php_cgi = php;
        c2.php_workers = 1;
        c2.self_exe = self;
        s = sv_server_start(&c2, err, sizeof(err));
        adm_use(s);
        CHECK(s != NULL, "server with PHP: %s", err);
        if (s) {
            pthread_create(&th, NULL, run_server, s);
            port = sv_server_port(s);
            char lh[64];
            snprintf(lh, sizeof(lh), "localhost:%d", port);
            r = http_host(port, lh, "GET", "/send.php", NULL);      // (una pagina del sito: sull'host del sito)
            CHECK(r.status == 200 && has(&r, "sent"), "php mail(): %d %s", r.status, r.body);
            free(r.body);
            r = http(port, "GET", "/.segvault/mail/api/messages/latest", NULL);
            CHECK(has(&r, "\"subject\":\"Benvenuta\"") && has(&r, "eve@example.com") && has(&r, "Ciao Eve") && has(&r, "\"site\":\"\""),
                  "caught from PHP: %s", r.body);
            free(r.body);
            snprintf(lh, sizeof(lh), "shop.localhost:%d", port);
            r = http_host(port, lh, "GET", "/", NULL);
            CHECK(r.status == 200 && has(&r, "sent"), "php mail() on a site: %d %s", r.status, r.body);
            free(r.body);
            r = http(port, "GET", "/.segvault/mail/api/messages/latest", NULL);
            CHECK(has(&r, "Dal negozio") && has(&r, "\"site\":\"shop\""), "PHP mail() of site shop -> mailbox shop: %s", r.body);
            free(r.body);
            sv_server_stop(s);
            pthread_join(th, NULL);
            sv_server_free(s);
        }
        printf("(real php-cgi tested: %s)\n", php);
    }

    // programmi e test automatici: le pagine di amministrazione con il segreto come token (senza cookie, senza Origin);
    // il link monouso via API solo con il segreto, anche dallo stesso utente del sistema
    {
        SvServerConfig cb = cfg;
        cb.token = "tokm";
        s = sv_server_start(&cb, err, sizeof(err));
        adm_use(s);
        CHECK(s != NULL, "server with a token: %s", err);
        if (s) {
            pthread_create(&th, NULL, run_server, s);
            int pb = sv_server_port(s);
            char hh[64];
            snprintf(hh, sizeof(hh), SV_ADMIN_HOST ":%d", pb);
            r = http_raw(pb, hh, "GET", "/.segvault/mail/api/messages", "Authorization: Bearer tokm\r\n");
            CHECK(r.status == 200 && has(&r, "\"total\""), "mail API with the token: %d %.100s", r.status, r.body);
            free(r.body);
            r = http_raw(pb, hh, "GET", "/.segvault/mail/api/messages", "Authorization: Bearer nope\r\n");
            CHECK(r.status == 401, "wrong token refused: %d", r.status);
            free(r.body);
            r = http_raw(pb, hh, "DELETE", "/.segvault/mail/api/messages", "Authorization: Bearer tokm\r\n");
            CHECK(r.status == 200, "delete with the token (no Origin needed): %d %.100s", r.status, r.body);
            free(r.body);
            char lh[64];
            snprintf(lh, sizeof(lh), "localhost:%d", pb);
            r = http_raw(pb, lh, "POST", "/api/v1/admin-link", "Content-Length: 0\r\n");
            CHECK(r.status == 401, "admin link without the token refused: %d", r.status);
            free(r.body);
            r = http_raw(pb, lh, "POST", "/api/v1/admin-link", "Authorization: Bearer tokm\r\nContent-Length: 0\r\n");
            CHECK(r.status == 200 && has(&r, "http://" SV_ADMIN_HOST) && has(&r, "/.segvault/login?code="), "admin link with the token: %d %.200s", r.status, r.body);
            free(r.body);
            // con un segreto la pagina "Sign in" chiede la password (root-password o token); sbagliata: niente cookie;
            // da un'altra origine: rifiutata; giusta: cookie e la pagina chiesta
            r = http_raw(pb, hh, "GET", "/.segvault/mail/", NULL);
            CHECK(r.status == 401 && has(&r, "name=\"password\"") && has(&r, "root-password") && has(&r, "value=\"/.segvault/mail/\""),
                  "sign-in page asks for the password: %d %.400s", r.status, r.body);
            free(r.body);
            char fx[600];
            snprintf(fx, sizeof(fx), "Origin: http://%s\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 13\r\n\r\npassword=nope", hh);
            r = http_raw(pb, hh, "POST", "/.segvault/login", fx);
            CHECK(r.status == 401 && !strstr(r.head, "sv_admin=") && has(&r, "Wrong password"), "wrong password: %d %.200s", r.status, r.body);
            free(r.body);
            snprintf(fx, sizeof(fx), "Origin: http://evil.localhost:%d\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 13\r\n\r\npassword=tokm", pb);
            r = http_raw(pb, hh, "POST", "/.segvault/login", fx);
            CHECK(r.status == 403 && !strstr(r.head, "sv_admin="), "password form from another origin refused: %d", r.status);
            free(r.body);
            const char* fb = "password=tokm&next=%2F.segvault%2Fmail%2F";
            snprintf(fx, sizeof(fx), "Origin: http://%s\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: %d\r\n\r\n%s", hh, (int)strlen(fb), fb);
            r = http_raw(pb, hh, "POST", "/.segvault/login", fx);
            CHECK(r.status == 303 && strstr(r.head, "sv_admin=") && strstr(r.head, "HttpOnly") && strstr(r.head, "Location: /.segvault/mail/"),
                  "right password signs in: %d %.300s", r.status, r.head);
            free(r.body);
            // tentativi a raffica: dopo 10 sbagliati in un minuto si aspetta, anche con quella giusta
            for (int i = 0; i < 10; i++) {
                snprintf(fx, sizeof(fx), "Origin: http://%s\r\nContent-Length: 13\r\n\r\npassword=bad%d", hh, i);
                r = http_raw(pb, hh, "POST", "/.segvault/login", fx);
                free(r.body);
            }
            snprintf(fx, sizeof(fx), "Origin: http://%s\r\nContent-Length: 13\r\n\r\npassword=tokm", hh);
            r = http_raw(pb, hh, "POST", "/.segvault/login", fx);
            CHECK(r.status == 429 && !strstr(r.head, "sv_admin="), "too many wrong passwords: wait: %d", r.status);
            free(r.body);
            sv_server_stop(s);
            pthread_join(th, NULL);
            sv_server_free(s);
        }
    }

    // mail spento: niente pagine
    SvServerConfig c3 = { .port = 0, .quiet = true };
    s = sv_server_start(&c3, err, sizeof(err));
    adm_use(s);
    pthread_create(&th, NULL, run_server, s);
    r = http(sv_server_port(s), "GET", "/.segvault/mail/", NULL);
    CHECK(r.status == 404 && has(&r, "--mail-port"), "mail off: %d %s", r.status, r.body);
    free(r.body);
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);

    db_shutdown();

    // ── P4.14: inoltro di un messaggio a un server SMTP vero ──
    {
        char rd[400], ep[500], resp[2000], url[300], ca[500];
        snprintf(rd, sizeof(rd), "%s/relay", tmp);
        mkdir(rd, 0755);
        snprintf(ep, sizeof(ep), "%s/1.eml", rd);
        FILE* f = fopen(ep, "wb");
        if (f) { fputs("Return-Path: <anna@example.com>\r\nX-SegVault-Rcpt: bob@example.com, carla@example.com\r\nFrom: Anna <anna@example.com>\r\n"
                       "To: bob@example.com\r\nSubject: Ordine\r\n\r\nriga uno\r\n.punto iniziale\nLF da solo\r\n", f); fclose(f); }
        snprintf(ep, sizeof(ep), "%s/2.eml", rd);
        f = fopen(ep, "wb");
        if (f) { fputs("Return-Path: <a@x.org NOTIFY=SUCCESS>\r\nX-SegVault-Rcpt: bob@example.com\r\nSubject: x\r\n\r\nx\r\n", f); fclose(f); }
        char e2[200];
        MailStore* ks = mail_store_open(rd, e2, sizeof(e2));
        JsonBuf out = {0};
        const char* ct;
        const char* xh;
        CHECK(ks && mail_web(ks, "POST", "/api/messages/1/release", "", &out, &ct, &xh) == 400 && out.data && strstr(out.data, "--mail-relay"),
              "release without a relay: 400 with the option to use: %s", out.data ? out.data : "");
        free(out.data);
        CHECK(!mail_set_relay(ks, "smtp+plain://u:p@mail.example.com:25", NULL, e2, sizeof(e2)) && strstr(e2, "clear text"),
              "a password in clear text to another host refused: %s", e2);
        CHECK(!mail_set_relay(ks, "http://x", NULL, e2, sizeof(e2)) && mail_set_relay(ks, "smtp://mail.example.com", NULL, e2, sizeof(e2)), "relay address checked");
        Sink k;
        // in chiaro, su 127.0.0.1: AUTH PLAIN, busta originale, intestazioni di SegVault tolte, "." raddoppiato, CRLF
        sink_open(&k, 0, false, NULL);
        snprintf(url, sizeof(url), "smtp+plain://user:pa%%3Ass@127.0.0.1:%d", k.port);
        int st = relay_try(ks, &k, url, NULL, "dest@example.org, nobody@example.org", resp, sizeof(resp));
        CHECK(st == 200 && strstr(resp, "\"accepted\":1") && strstr(resp, "nobody@example.org refused"), "plain relay: one accepted, one refused (%d): %s", st, resp);
        CHECK(strstr(k.log, "AUTH PLAIN AHVzZXIAcGE6c3M=") && strstr(k.log, "MAIL FROM:<anna@example.com>") && strstr(k.log, "RCPT TO:<dest@example.org>") &&
              strstr(k.log, "D:Subject: Ordine") && !strstr(k.log, "X-SegVault-Rcpt") && !strstr(k.log, "D:Return-Path") &&
              strstr(k.log, "D:..punto iniziale") && strstr(k.log, "D:LF da solo"), "plain relay dialogue: %s", k.log);
        // la password dalla variabile d'ambiente (fuori dalla riga di comando)
        setenv("SEGVAULT_MAIL_RELAY_PASSWORD", "pa:ss", 1);
        sink_open(&k, 0, false, NULL);
        snprintf(url, sizeof(url), "smtp+plain://user@127.0.0.1:%d", k.port);
        st = relay_try(ks, &k, url, NULL, "dest@example.org", resp, sizeof(resp));
        unsetenv("SEGVAULT_MAIL_RELAY_PASSWORD");
        CHECK(st == 200 && strstr(k.log, "AUTH PLAIN AHVzZXIAcGE6c3M="), "relay password from SEGVAULT_MAIL_RELAY_PASSWORD (%d): %s", st, resp);
        // destinatari con un comando SMTP dentro e mittente non valido: rifiutati prima di collegarsi
        out = (JsonBuf){0};
        int s2 = mail_web(ks, "POST", "/api/messages/1/release", "to=a@x.org%3E%20NOTIFY%3DNEVER,b@y.org%0D%0ADATA", &out, &ct, &xh);
        CHECK(s2 == 400 && out.data && strstr(out.data, "no valid recipient"), "recipients with SMTP syntax inside refused: %d %s", s2, out.data ? out.data : "");
        free(out.data);
        out = (JsonBuf){0};
        s2 = mail_web(ks, "POST", "/api/messages/2/release", "to=dest@example.org", &out, &ct, &xh);
        CHECK(s2 == 502 && out.data && strstr(out.data, "invalid sender"), "a sender with SMTP syntax inside refused: %d %s", s2, out.data ? out.data : "");
        free(out.data);
        sink_open(&k, 0, false, NULL);
        snprintf(url, sizeof(url), "smtp+plain://127.0.0.1:%d", k.port);
        st = relay_try(ks, &k, url, NULL, "", resp, sizeof(resp));
        CHECK(st == 200 && strstr(resp, "\"accepted\":2") && strstr(k.log, "RCPT TO:<carla@example.com>") && !strstr(k.log, "AUTH"),
              "no to=: the original recipients, no AUTH without a user (%d): %s", st, resp);
        sink_open(&k, 0, false, NULL);
        snprintf(url, sizeof(url), "smtp://user:pa%%3Ass@127.0.0.1:%d", k.port);
        st = relay_try(ks, &k, url, NULL, "dest@example.org", resp, sizeof(resp));
        CHECK(st == 502 && strstr(resp, "does not offer STARTTLS") && !strstr(k.log, "AUTH"), "smtp:// never sends the password without STARTTLS (%d): %s", st, resp);
        // con TLS: la CA locale di SegVault fa da CA del server
        char cd[400], te[300];
        snprintf(cd, sizeof(cd), "%s/relay-certs", tmp);
        TlsCtx* t = tls_create(cd, te, sizeof(te));
        if (t) {
            snprintf(ca, sizeof(ca), "%s/ca.crt", cd);
            sink_open(&k, 0, true, t);
            snprintf(url, sizeof(url), "smtp://user:pa%%3Ass@localhost:%d", k.port);
            st = relay_try(ks, &k, url, ca, "dest@example.org", resp, sizeof(resp));
            char* tl = strstr(k.log, "[tls]");
            char* au = strstr(k.log, "AUTH PLAIN");
            CHECK(st == 200 && tl && au && tl < au && strstr(k.log, "D:Subject: Ordine"), "STARTTLS relay: AUTH only after TLS (%d): %s %.300s", st, resp, k.log);
            sink_open(&k, 2, false, t);
            snprintf(url, sizeof(url), "smtps://user:pa%%3Ass@localhost:%d", k.port);
            st = relay_try(ks, &k, url, ca, "dest@example.org", resp, sizeof(resp));
            CHECK(st == 200 && strstr(k.log, "[tls]") == k.log && strstr(k.log, "AUTH PLAIN"), "smtps:// relay: TLS from the start (%d): %s", st, resp);
            sink_open(&k, 0, true, t);
            snprintf(url, sizeof(url), "smtp://user:pa%%3Ass@localhost:%d", k.port);
            st = relay_try(ks, &k, url, NULL, "dest@example.org", resp, sizeof(resp));
            CHECK(st == 502 && strstr(resp, "not valid") && !strstr(k.log, "AUTH"), "a certificate the system does not trust: refused, no password sent (%d): %s", st, resp);
            tls_free(t);
        } else printf("(OpenSSL not available: TLS relay not tested: %s)\n", te);
        mail_store_free(ks);
    }

    // ── P4.14: controlli HTML e link, tutti locali ──
    {
        char cd[400], ep[500];
        snprintf(cd, sizeof(cd), "%s/check", tmp);
        mkdir(cd, 0755);
        snprintf(ep, sizeof(ep), "%s/1.eml", cd);
        FILE* f = fopen(ep, "wb");
        if (f) { fputs("From: Shop <shop@example.com>\r\nTo: bob@example.com\r\nSubject: Ordine\r\nMIME-Version: 1.0\r\n"
                       "Content-Type: text/html; charset=utf-8\r\n\r\n"
                       "<p>Ciao <a href=\"http://localhost:8080/order?id=1&amp;x=2\">ordine</a> <a href='/account'>account</a>"
                       " <a href=\"#\">x</a> <a href=\"javascript:void(0)\">y</a> <a href=\"https://shop.example.org/ok\">ok</a>"
                       " <img src=\"https://cdn.example.org/logo.png\"> <img src=\"https://cdn.example.org/a.png\" alt=\"\">"
                       " <img src=\"images/b.png\" alt=\"b\"> <a href=\"http://www.example.org\">http</a> <a href=\"https://app.test/x\">t</a>"
                       "<script>alert(1)</script></p>\r\n", f); fclose(f); }
        snprintf(ep, sizeof(ep), "%s/2.eml", cd);
        f = fopen(ep, "wb");
        if (f) { fputs("From: Shop <shop@example.com>\r\nTo: bob@example.com\r\nSubject: Ok\r\nDate: Fri, 11 Dec 2026 10:00:00 +0000\r\n"
                       "Message-ID: <1@example.com>\r\nMIME-Version: 1.0\r\nContent-Type: multipart/alternative; boundary=\"b\"\r\n\r\n"
                       "--b\r\nContent-Type: text/plain\r\n\r\nVedi https://shop.example.org/o/1\r\n"
                       "--b\r\nContent-Type: text/html\r\n\r\n<p><a href=\"https://shop.example.org/o/1\">o</a><img src=\"https://cdn.example.org/l.png\" alt=\"Logo\"></p>\r\n"
                       "--b--\r\n", f); fclose(f); }
        snprintf(ep, sizeof(ep), "%s/3.eml", cd);
        f = fopen(ep, "wb");
        if (f) { fputs("From: a@example.com\r\nSubject: s\r\nDate: Fri, 11 Dec 2026 10:00:00 +0000\r\nMessage-ID: <3@x>\r\n\r\n"
                       "Reset: http://127.0.0.1:8000/reset?t=abc\r\n", f); fclose(f); }
        char e2[200];
        MailStore* ks = mail_store_open(cd, e2, sizeof(e2));
        JsonBuf out = {0};
        const char* ct;
        const char* xh;
        int st = ks ? mail_web(ks, "GET", "/api/messages/1/check", "", &out, &ct, &xh) : 0;
        const char* o = out.data ? out.data : "";
        CHECK(st == 200 && strstr(o, "\"check\":\"no-date\"") && strstr(o, "\"check\":\"no-text-part\"") && strstr(o, "\"check\":\"script\""),
              "check: headers, text part, script (%d): %s", st, o);
        CHECK(strstr(o, "http://localhost:8080/order?id=1&x=2") && strstr(o, "https://app.test/x") && strstr(o, "\"check\":\"relative-url\",\"message\":\"A relative link")
              && strstr(o, "\"detail\":\"/account\"") && strstr(o, "\"detail\":\"images/b.png\"") && strstr(o, "javascript-url") && strstr(o, "That points to") == NULL,
              "check: local, relative and javascript links: %s", o);
        CHECK(strstr(o, "\"check\":\"img-no-alt\"") && strstr(o, "\"links\":7,\"images\":3") && strstr(o, "\"detail\":\"http://www.example.org\"")
              && !strstr(o, "shop.example.org/ok"), "check: alt text, counts, http info, clean links not reported: %s", o);
        // una sola img senza alt (alt="" conta come presente)
        const char* a1 = strstr(o, "img-no-alt");
        CHECK(a1 && !strstr(a1 + 1, "img-no-alt"), "alt=\"\" counts as alt text: %s", o);
        free(out.data);
        out = (JsonBuf){0};
        st = mail_web(ks, "GET", "/api/messages/2/check", "", &out, &ct, &xh);
        CHECK(st == 200 && out.data && strstr(out.data, "\"issues\":[]") && strstr(out.data, "\"links\":1,\"images\":1"), "clean message: no issues (%d): %s", st, out.data ? out.data : "");
        free(out.data);
        out = (JsonBuf){0};
        st = mail_web(ks, "GET", "/api/messages/3/check", "", &out, &ct, &xh);
        CHECK(st == 200 && out.data && strstr(out.data, "http://127.0.0.1:8000/reset?t=abc") && strstr(out.data, "\"check\":\"no-subject\"") == NULL,
              "a local address in the plain-text part: %d %s", st, out.data ? out.data : "");
        free(out.data);
        out = (JsonBuf){0};
        st = mail_web(ks, "GET", "/api/messages/99/check", "", &out, &ct, &xh);
        CHECK(st == 404, "check of a missing message: 404 (%d)", st);
        free(out.data);
        out = (JsonBuf){0};
        CHECK(mail_web(ks, "POST", "/api/messages/1/check", "", &out, &ct, &xh) == 405, "check is GET only");
        free(out.data);
        out = (JsonBuf){0};
        st = mail_web(ks, "GET", "/", "", &out, &ct, &xh);
        CHECK(st == 200 && out.data && strstr(out.data, "data-t=\"check\"") && strstr(out.data, "Checks"), "the page has a Checks tab");
        free(out.data);
        mail_store_free(ks);
    }

    // ── P4.14: conservazione anche per spazio: i più vecchi se ne vanno, il più recente resta sempre ──
    {
        char kd[400], ep[500];
        snprintf(kd, sizeof(kd), "%s/keep", tmp);
        mkdir(kd, 0755);
        char body[1000];
        memset(body, 'x', sizeof(body));
        memcpy(body, "Subject: s\r\n\r\n", 15);
        for (int i = 1; i <= 5; i++) {
            snprintf(ep, sizeof(ep), "%s/%d.eml", kd, i);
            FILE* f = fopen(ep, "wb");
            if (f) { fwrite(body, 1, sizeof(body), f); fclose(f); }
        }
        char e2[200];
        MailStore* ks = mail_store_open(kd, e2, sizeof(e2));
        CHECK(ks && mail_count(ks) == 5 && mail_bytes(ks) == 5000, "store with 5 messages of 1000 bytes: %d %lld", ks ? mail_count(ks) : -1, ks ? mail_bytes(ks) : -1);
        if (ks) {
            mail_set_limits(ks, 0, 2500);
            snprintf(ep, sizeof(ep), "%s/3.eml", kd);
            struct stat st3;
            bool gone3 = stat(ep, &st3) != 0;
            snprintf(ep, sizeof(ep), "%s/4.eml", kd);
            CHECK(mail_count(ks) == 2 && mail_bytes(ks) == 2000 && gone3 && stat(ep, &st3) == 0,
                  "2500-byte limit keeps the 2 newest and deletes the others' files: %d %lld", mail_count(ks), mail_bytes(ks));
            mail_set_limits(ks, 1, 0);
            CHECK(mail_count(ks) == 1, "count limit 1: %d", mail_count(ks));
            mail_set_limits(ks, 0, 10);
            CHECK(mail_count(ks) == 1 && mail_bytes(ks) == 1000, "the newest stays even when alone it is over the limit: %d", mail_count(ks));
            mail_store_free(ks);
        }
    }
    char rm[400];
    snprintf(rm, sizeof(rm), "rm -rf %s", tmp);
    if (system(rm)) {}
    printf("test_mail: %d checks, %d failed\n", g_tests, g_fail);
    return g_fail ? 1 : 0;
}
