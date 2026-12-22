/*
SCOPO: pagine di amministrazione (cruscotto, posta catturata) sulla loro origine SV_ADMIN_HOST: chiave
       dell'installazione, cookie di sessione firmato, link monouso, accesso, rimando dalle vecchie URL, controlli
       sulle modifiche. Diviso da server.c (CR-M6); i tipi comuni stanno in server_int.h.
*/
#ifdef _WIN32
  #define _CRT_RAND_S
#endif
#include "app_icon_png.h"   // tools/app_icon.sh
#include "server_int.h"
#include <fcntl.h>

// pagine di amministrazione del computer (cruscotto, posta catturata con il suo inoltro): solo da questo computer e
// solo sull'host SV_ADMIN_HOST (un'origine tutta loro). Prima rispondevano su ogni host locale che non fosse un sito,
// quindi anche su http://localhost:PORTA/, dove sta il sito predefinito (la cartella web, come htdocs di XAMPP): il
// suo JavaScript, o un plugin, le leggeva con una fetch della stessa origine (email catturate, link di reset compresi).
// Un dominio che punta a 127.0.0.1 (DNS rebinding) non ha questo Host. In più ci vuole il cookie di sessione (admin_ok)
static bool admin_request(const Request* rq) {
    return client_is_local(rq) && rq->admin_host;
}

// HMAC-SHA256 (RFC 2104) del testo msg con la chiave dell'installazione
static void admin_hmac(const uint8_t key[32], const char* msg, char hex[65]) {
    size_t ml = strlen(msg);
    uint8_t* b = malloc(64 + (ml > 32 ? ml : 32));
    uint8_t ih[32], mac[32];
    memset(mac, 0, sizeof(mac));
    if (b) {
        for (int i = 0; i < 64; i++) b[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36);
        memcpy(b + 64, msg, ml);
        auth_sha256(b, 64 + ml, ih);
        for (int i = 0; i < 64; i++) b[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x5c);
        memcpy(b + 64, ih, 32);
        auth_sha256(b, 96, mac);
        free(b);
    }
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { hex[2 * i] = hx[mac[i] >> 4]; hex[2 * i + 1] = hx[mac[i] & 15]; }
    hex[64] = '\0';
}
// cookie di sessione: "1.SCADENZA.CASUALE.HMAC" (30 giorni). Niente stato nel server: vale finché la chiave non cambia
static bool admin_cookie_make(SvServer* s, char* out, size_t n) {
    char nonce[40], msg[96], mac[65];
    if (!sv_random_token(nonce, 16)) return false;
    snprintf(msg, sizeof(msg), "1.%lld.%s", (long long)time(NULL) + 30LL * 86400, nonce);
    admin_hmac(s->admin_key, msg, mac);
    snprintf(out, n, "%s.%s", msg, mac);
    return true;
}
static bool admin_ok(SvServer* s, const Request* rq) {
    const char* c = rq->admin_cookie;
    const char* dot = strrchr(c, '.');
    if (strncmp(c, "1.", 2) || !dot || strlen(dot + 1) != 64 || (size_t)(dot - c) >= 96) return false;
    char msg[96], mac[65];
    memcpy(msg, c, (size_t)(dot - c));
    msg[dot - c] = '\0';
    if (atoll(msg + 2) < (long long)time(NULL)) return false;
    admin_hmac(s->admin_key, msg, mac);
    return secret_equal(mac, dot + 1);
}
// codice monouso di un link (admin_login): valido una volta, per 10 minuti
static bool admin_code_take(SvServer* s, const char* code) {
    if (strlen(code) != 32) return false;
    bool ok = false;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; i < 4; i++)
        if (s->admin_code[i][0] && s->admin_code_exp[i] > now && secret_equal(s->admin_code[i], code)) { s->admin_code[i][0] = '\0'; ok = true; }
    mx_unlock(&s->conn_mx);
    return ok;
}
// https: il link porta all'origine HTTPS (porta https) invece che a quella http
static bool admin_link(SvServer* s, bool https, const char* next, char* out, size_t n) {
    char code[40];
    if (!s || !out || !sv_random_token(code, 16)) return false;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    int k = 0;
    for (int i = 1; i < 4; i++) if (s->admin_code_exp[i] < s->admin_code_exp[k]) k = i;   // il più vecchio o scaduto
    snprintf(s->admin_code[k], sizeof(s->admin_code[k]), "%s", code);
    s->admin_code_exp[k] = now + 10 * 60 * 1000;
    mx_unlock(&s->conn_mx);
    bool nx = next && !strncmp(next, "/.segvault/", 11) && !strpbrk(next, "\r\n\\&#") && !strstr(next, "//");
    snprintf(out, n, "%s://%s:%d/.segvault/login?code=%s%s%s", https ? "https" : "http", SV_ADMIN_HOST, https ? sv_server_https_port(s) : s->port,
             code, nx ? "&next=" : "", nx ? next : "");
    return true;
}
bool sv_server_admin_link(SvServer* s, const char* next, char* out, size_t n) { return admin_link(s, false, next, out, n); }
// chiave dell'installazione: dal file (64 cifre esadecimali), altrimenti nuova (e salvata, solo il proprietario)
bool admin_key_load(SvServer* s) {
    const char* path = s->cfg.admin_key_file;
    char hx[80] = "";
    bool have = false;
    if (path) {
        FILE* f = fopen(path, "rb" SV_FE);
        if (f) { size_t l = fread(hx, 1, 64, f); fclose(f); hx[l < 64 ? l : 64] = '\0'; have = l == 64 && strspn(hx, "0123456789abcdef") == 64; }
    }
    if (!have) {
        if (!sv_random_token(hx, 32)) return false;
        if (path) {
            remove(path);                                     // (un file rovinato si rifà: le sessioni vecchie scadono)
#ifdef _WIN32
            FILE* f = fopen(path, "wb");
#else
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            FILE* f = fd >= 0 ? fdopen(fd, "wb") : NULL;
            if (!f && fd >= 0) close(fd);
#endif
            if (f) {
                bool ok = fprintf(f, "%s\n", hx) > 0;
                ok = fclose(f) == 0 && ok;
#ifdef _WIN32
                if (ok) sv_win_private(path, 0);
#endif
                if (!ok) remove(path);
            }
        }
    }
    for (int i = 0; i < 32; i++) {
        char b[3] = { hx[2 * i], hx[2 * i + 1], 0 };
        s->admin_key[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    memset(hx, 0, sizeof(hx));
    return true;
}

// http://localhost:PORTA/.segvault/... (o la pagina principale senza index): rimando alla stessa pagina su SV_ADMIN_HOST,
// solo per chi è su questo computer, su un host locale e non su un sito. false = non è il caso (si continua)
bool admin_moved(SvServer* s, const Request* rq, Response* rs, const char* path) {
    if (!client_is_local(rq) || rq->site[0] || (rq->host[0] && !is_loopback_host(rq->host))) return false;
    // la porta dell'Host (quella che il browser usa), altrimenti quella del server
    char port[16] = "";
    const char* c = rq->host[0] == '[' ? strstr(rq->host, "]:") : strrchr(rq->host, ':');
    if (c) snprintf(port, sizeof(port), "%.10s", c + (rq->host[0] == '[' ? 2 : 1));
    else if (!rq->https) snprintf(port, sizeof(port), "%d", s->port);
    bool keepq = path == rq->path && rq->query[0];          // la stessa pagina: anche la query
    char loc[1500];
    snprintf(loc, sizeof(loc), "Location: %s://%s%s%s%.1000s%s%.400s\r\nCache-Control: no-store\r\n", rq->https ? "https" : "http",
             SV_ADMIN_HOST, port[0] ? ":" : "", port, path, keepq ? "?" : "", keepq ? rq->query : "");
    set_own_headers(rs, loc);
    rs->status = 302;
    rs->content_type = "text/plain; charset=utf-8";
    jb_lit(&rs->body, "The SegVault admin pages moved to http://" SV_ADMIN_HOST "/.segvault/\n");
    return true;
}

// intestazioni di ogni pagina di amministrazione (più quelle della pagina, per esempio il CSP sandbox di una email):
// non incorniciabili da altre origini, nessun Referer verso fuori, niente cache. same-origin e non no-referrer: con
// no-referrer il browser manda "Origin: null" col modulo di accesso (POST da navigazione) e admin_form_login lo rifiuta
static void admin_headers(Response* rs) {
    char h[2048];
    snprintf(h, sizeof(h), "%.1500sX-Frame-Options: SAMEORIGIN\r\nContent-Security-Policy: frame-ancestors 'self'\r\n"
             "Referrer-Policy: same-origin\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n", rs->extra_headers ? rs->extra_headers : "");
    set_own_headers(rs, h);
}

static void admin_page(Response* rs, int status, const char* title, const char* msg) {
    rs->status = status;
    rs->content_type = "text/html; charset=utf-8";
    jb_lit(&rs->body, "<!doctype html><meta charset=utf-8><link rel=\"icon\" href=\"" APP_ICON_PNG "\"><title>SegVault</title><style>body{font:15px system-ui,sans-serif;"
                      "max-width:640px;margin:60px auto;padding:0 20px;color:#222}code{background:#f2f2f2;padding:2px 5px;border-radius:4px}</style><h1>");
    jb_raw(&rs->body, title, strlen(title));
    jb_lit(&rs->body, "</h1><p>");
    jb_raw(&rs->body, msg, strlen(msg));
    jb_lit(&rs->body, "</p>");
}

// pagina "Sign in": dove si apre dall'app e il modulo per entrare (con un segreto la password: il file root-password
// della cartella dei dati o il token; senza, in modalità aperta, un pulsante). next = la pagina chiesta
static void admin_signin_page(SvServer* s, const char* path, Response* rs, int status, const char* err) {
    const char* sec = s->token ? s->token : s->root_pw;
    char next[300] = "/.segvault/";
    if (path && !strncmp(path, "/.segvault/", 11) && strlen(path) < sizeof(next) && strspn(path, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/._-") == strlen(path) && !strstr(path, "//"))
        snprintf(next, sizeof(next), "%s", path);
    admin_page(rs, status, "Sign in to SegVault",
               "In the SegVault app: <b>Server</b> tab, then <b>Admin pages</b> (with the server running); for HTTPS, "
               "then the HTTPS link on the page that opens. Or here:");
    if (err) { jb_lit(&rs->body, "<p style=\"color:#b00020\">"); jb_raw(&rs->body, err, strlen(err)); jb_lit(&rs->body, "</p>"); }
    jb_lit(&rs->body, "<form method=\"post\" action=\"/.segvault/login\"><input type=\"hidden\" name=\"next\" value=\"");
    jb_raw(&rs->body, next, strlen(next));
    jb_lit(&rs->body, "\">");
    if (sec) jb_lit(&rs->body, "<p><label>Root password: in the app, Server tab, <b>Root password</b>, <b>Copy</b> (or the file "
                               "<code>root-password</code> in the data folder, or the server token)<br>"
                               "<input type=\"password\" name=\"password\" autocomplete=\"current-password\" autofocus "
                               "style=\"width:100%;padding:8px;margin-top:6px;font:inherit\"></label></p>");
    jb_lit(&rs->body, "<p><button style=\"padding:8px 18px;font:inherit\">Sign in</button></p></form>");
    admin_headers(rs);
}

// POST /.segvault/login (modulo della pagina "Sign in"): la password giusta lascia il cookie di sessione. Solo dalla
// stessa origine (Origin / Sec-Fetch-Site, se il browser li manda); dopo 10 tentativi sbagliati in un minuto si aspetta
static void admin_cookie_reply(SvServer* s, Request* rq, Response* rs, char* next, size_t nn);
static void admin_form_login(SvServer* s, Request* rq, Response* rs) {
    bool same = !rq->origin[0] || (!strncmp(rq->origin, "http://", 7) && !strcasecmp(rq->origin + 7, rq->host)) ||
                (!strncmp(rq->origin, "https://", 8) && !strcasecmp(rq->origin + 8, rq->host));
    if (!same || (rq->fetch_site[0] && strcmp(rq->fetch_site, "same-origin") && strcmp(rq->fetch_site, "none"))) {
        admin_page(rs, 403, "Sign in from the SegVault page", "The sign-in form works only from the SegVault admin pages: "
                   "<a href=\"/.segvault/\">open the sign-in page again</a> and retry.");
        admin_headers(rs);
        return;
    }
    const char* form = rq->body ? rq->body : "";
    char pw[512] = "", next[600] = "";
    query_param(form, "password", pw, sizeof(pw));
    query_param(form, "next", next, sizeof(next));
    const char* sec = s->token ? s->token : s->root_pw;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    if (now - s->admin_fail_t0 > 60000) { s->admin_fail_t0 = now; s->admin_fail_n = 0; }
    bool wait = s->admin_fail_n >= 10;
    bool ok = !wait && (!sec || secret_equal(pw, sec));
    if (!ok && !wait) s->admin_fail_n++;
    mx_unlock(&s->conn_mx);
    memset(pw, 0, sizeof(pw));
    if (wait) { admin_signin_page(s, next, rs, 429, "Too many wrong passwords: wait a minute and try again."); return; }
    if (!ok) { admin_signin_page(s, next, rs, 401, "Wrong password."); return; }
    admin_cookie_reply(s, rq, rs, next, sizeof(next));
}

// GET /.segvault/login?code=...&next=...: un link monouso (sv_server_admin_link) lascia il cookie di sessione
static void admin_login(SvServer* s, Request* rq, Response* rs) {
    if (!strcmp(rq->method, "POST")) { admin_form_login(s, rq, rs); return; }
    char code[64] = "", next[600] = "";
    query_param(rq->query, "code", code, sizeof(code));
    query_param(rq->query, "next", next, sizeof(next));
    if (strcmp(rq->method, "GET") || !code[0] || !admin_code_take(s, code)) {
        admin_signin_page(s, next, rs, 403, "This link has expired: admin links work once and for 10 minutes.");
        return;
    }
    admin_cookie_reply(s, rq, rs, next, sizeof(next));
}

// accesso riuscito: il cookie di sessione e il rimando alla pagina chiesta (solo pagine di /.segvault/)
static void admin_cookie_reply(SvServer* s, Request* rq, Response* rs, char* next, size_t nn) {
    char ck[200];
    if (!admin_cookie_make(s, ck, sizeof(ck))) { json_error(rs, 500, "cannot create the session"); return; }
    if (strncmp(next, "/.segvault/", 11) || strpbrk(next, "\r\n\\") || strstr(next, "//")) snprintf(next, nn, "/.segvault/");
    // arrivati da un altro sito (il link HTTPS della dashboard http: per il browser http e https sono siti diversi)
    // Chrome non manda il cookie Strict neanche dopo il 303, che resta della navigazione partita là: una pagina che
    // si ricarica da sé è della stessa origine e il cookie parte. next va nell'HTML: solo caratteri sicuri
    bool hop = rq->fetch_site[0] && strcmp(rq->fetch_site, "same-origin") && strcmp(rq->fetch_site, "none");
    if (hop && strspn(next, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/._-?=") != strlen(next)) snprintf(next, nn, "/.segvault/");
    char h[1200];
    snprintf(h, sizeof(h), "Set-Cookie: sv_admin=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000%s\r\n%s%s%s",
             ck, rq->https ? "; Secure" : "", hop ? "" : "Location: ", hop ? "" : next, hop ? "" : "\r\n");
    set_own_headers(rs, h);
    if (hop) {
        rs->status = 200;
        rs->content_type = "text/html; charset=utf-8";
        jb_lit(&rs->body, "<!doctype html><meta charset=utf-8><meta http-equiv=\"refresh\" content=\"0;url=");
        jb_raw(&rs->body, next, strlen(next));
        jb_lit(&rs->body, "\"><title>SegVault</title><p>Signed in: <a href=\"");
        jb_raw(&rs->body, next, strlen(next));
        jb_lit(&rs->body, "\">continue</a>.</p>");
    } else {
        rs->status = 303;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "signed in\n");
    }
    admin_headers(rs);
}

// richieste su SV_ADMIN_HOST: solo da questo computer, solo con il cookie di sessione; le modifiche (POST, DELETE)
// vogliono anche Origin uguale, Sec-Fetch-Site same-origin (se il browser lo manda) e X-SegVault-Admin
void admin_route(SvServer* s, Request* rq, Response* rs) {
    if (!admin_request(rq)) { json_error(rs, 403, "the SegVault admin pages answer only on this computer"); return; }
    if (!strcmp(rq->path, "/.segvault/login")) { admin_login(s, rq, rs); return; }
    // programmi e test automatici (l'API della posta da Playwright, pytest): il segreto come token. Un browser non
    // aggiunge Authorization da un'altra origine senza preflight, quindi niente CSRF e niente altri controlli
    const char* sec = s->token ? s->token : s->root_pw;
    bool bearer = sec && rq->auth[0] && !strncasecmp(rq->auth, "Bearer ", 7) && secret_equal(rq->auth + 7, sec);
    if (!bearer && (!rq->admin_cookie[0] || !admin_ok(s, rq))) {
        admin_signin_page(s, rq->path, rs, 401, NULL);
        return;
    }
    bool get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    if (!get && !bearer) {
        bool same = rq->origin[0] && ((!strncmp(rq->origin, "http://", 7) && !strcasecmp(rq->origin + 7, rq->host)) ||
                                      (!strncmp(rq->origin, "https://", 8) && !strcasecmp(rq->origin + 8, rq->host)));
        if (!same || (rq->fetch_site[0] && strcmp(rq->fetch_site, "same-origin")) || !rq->admin_hdr) {
            json_error(rs, 403, "changes come only from the SegVault admin pages (Origin, Sec-Fetch-Site, X-SegVault-Admin)");
            admin_headers(rs);
            return;
        }
    }
    // dalla dashboard http alla stessa su HTTPS già con l'accesso: il cookie http non vale là (SameSite=Strict,
    // http e https sono siti diversi), quindi un link monouso per l'origine HTTPS
    if (!strcmp(rq->path, "/.segvault/https") && get) {
        char link[400], loc[460];
        if (!sv_server_https_port(s) || !admin_link(s, true, NULL, link, sizeof(link))) { json_error(rs, 404, "HTTPS is off (start with --https-port 8443)"); admin_headers(rs); return; }
        snprintf(loc, sizeof(loc), "Location: %s\r\n", link);
        set_own_headers(rs, loc);
        rs->status = 302;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "moved\n");
        admin_headers(rs);
        return;
    }
    if (!strcmp(rq->path, "/")) {
        set_own_headers(rs, "Location: /.segvault/\r\n");
        rs->status = 302;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "moved\n");
        return;
    }
    if (!strcmp(rq->path, "/.segvault/mail") || !strncmp(rq->path, "/.segvault/mail/", 16)) {
        if (!s->mail) { json_error(rs, 404, "the mail catcher is off (start the server with --mail-port 1025)"); admin_headers(rs); return; }
        if (!strcmp(rq->path, "/.segvault/mail/api/events")) {
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            mail_events(s, rq, rs);
            return;
        }
        const char* ct = NULL;
        const char* xh = NULL;
        int st = mail_web(s->mail, rq->method, rq->path + 15, rq->query, &rs->body, &ct, &xh);
        if (st == 0 || st == 405) { free(rs->body.data); memset(&rs->body, 0, sizeof(rs->body)); json_error(rs, st ? 405 : 404, st ? "method not allowed" : "not found"); admin_headers(rs); return; }
        rs->status = st;
        rs->content_type = ct;
        rs->extra_headers = xh;
        admin_headers(rs);
        return;
    }
    if (!strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11)) { dashboard(s, rs); admin_headers(rs); return; }
    json_error(rs, 404, "not found (the admin pages are under /.segvault/)");
}

