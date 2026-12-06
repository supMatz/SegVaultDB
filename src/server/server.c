/*
SCOPO: server HTTP/1.1 minimo (socket POSIX / Winsock) e API JSON sopra db_api.h.
       Nessuna dipendenza esterna. Vedi server.h e docs/API.md.
*/
#include "server_int.h"


// sottostringa senza distinzione tra maiuscole e minuscole (strcasestr non c'è su Windows)
const char* ci_strstr(const char* h, const char* n) {
    size_t nl = strlen(n);
    for (; *h; h++) if (!strncasecmp(h, n, nl)) return h;
    return nl ? NULL : h;
}

const char* status_text(int st) {
    switch (st) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return st < 300 ? "OK" : st < 400 ? "Redirect" : st < 500 ? "Client Error" : "Server Error";
    }
}

bool send_all(sock_t fd, const char* p, size_t n) {
    while (n > 0) {
        int chunk = n > (1u << 30) ? (1 << 30) : (int)n;
        int w = (int)send(fd, p, chunk, SEND_FLAGS);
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

// tipi che vale la pena comprimere (testo); le immagini e i video sono già compressi
bool compressible(const char* ctype) {
    if (!ctype) return true;                               // JSON dell'API
    return !strncmp(ctype, "text/", 5) || strstr(ctype, "json") || strstr(ctype, "javascript") ||
           strstr(ctype, "xml") || strstr(ctype, "svg") || strstr(ctype, "wasm") || strstr(ctype, "font/ttf");
}


static bool send_response(SvServer* s, sock_t fd, const Request* rq, Response* rs) {
    JsonBuf h = {0};
    const char* body = rs->body.oom ? NULL : rs->body.data;
    size_t blen = rs->body.oom ? 0 : rs->body.len;
    uint8_t* gz = NULL;
    bool gzipped = false;
    if (rq && rq->accept_gzip && !rs->file && blen >= GZIP_MIN && blen <= GZIP_MAX && (rs->status == 200 || rs->status == 404) &&
        compressible(rs->content_type) && !(rs->extra_headers && ci_strstr(rs->extra_headers, "Content-Encoding"))) {
        size_t gl;
        gz = gzip_compress((const uint8_t*)body, blen, &gl);
        if (gz && gl < blen) { body = (const char*)gz; blen = gl; gzipped = true; }
    }
    unsigned long long clen = rs->file ? (unsigned long long)rs->file_len : (unsigned long long)blen;
    jb_printf(&h,
        "HTTP/1.1 %d %s\r\n"
        "Server: SegVault/" SV_VERSION_STR "\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %llu\r\n"
        "Connection: %s\r\n"
        "X-Content-Type-Options: nosniff\r\n",
        rs->status, status_text(rs->status),
        rs->content_type ? rs->content_type : "application/json; charset=utf-8",
        clen, rs->close ? "close" : "keep-alive");
    if (gzipped) jb_lit(&h, "Content-Encoding: gzip\r\n");
    if (gzipped || (rs->content_type && !rs->file && compressible(rs->content_type) && rs->status == 200))
        jb_lit(&h, "Vary: Accept-Encoding\r\n");
    bool own_acao = rs->extra_headers && ci_strstr(rs->extra_headers, "Access-Control-Allow-Origin");
    if (s->cors && !own_acao) {
        // origine ammessa: "*" oppure quella configurata, ripetuta solo se coincide con la richiesta
        const char* allow = !strcmp(s->cors, "*") ? "*" : (rq && !strcmp(rq->origin, s->cors) ? s->cors : NULL);
        if (allow) jb_printf(&h, "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n", allow);
    }
    if (rs->extra_headers) jb_raw(&h, rs->extra_headers, strlen(rs->extra_headers));
    jb_lit(&h, "\r\n");
    bool head_only = (rq && !strcmp(rq->method, "HEAD")) || rs->status == 304;
    // intestazione e corpo piccolo in un solo invio
    if (!h.oom && !head_only && !rs->file && blen > 0 && blen <= 16384) { jb_raw(&h, body, blen); blen = 0; head_only = true; }
    bool ok = !h.oom && send_all(fd, h.data, h.len);
    free(h.data);
    if (ok && !head_only && rs->file) {                     // file statico a pezzi: niente copia intera in memoria
#ifdef _WIN32
        ok = _fseeki64(rs->file, rs->file_off, SEEK_SET) == 0;
#else
        ok = fseeko(rs->file, (off_t)rs->file_off, SEEK_SET) == 0;
#endif
        char chunk[65536];
        long long left = rs->file_len;
        while (ok && left > 0) {
            size_t want = left < (long long)sizeof(chunk) ? (size_t)left : sizeof(chunk);
            size_t got = fread(chunk, 1, want, rs->file);
            if (got == 0) { ok = false; break; }              // file accorciato nel frattempo
            ok = send_all(fd, chunk, got);
            left -= (long long)got;
        }
    } else if (ok && !head_only && blen > 0) ok = send_all(fd, body, blen);
    free(gz);
    return ok;
}

// testo su una riga, accorciato (per il registro)
// testo di una riga di registro (stderr, registro delle richieste, audit): spazi compressi, byte di controllo
// come \xNN (un percorso con %1b[2J non pulisce più il terminale, uno con %0a non inventa righe), e le
// password nascoste: la stringa dopo IDENTIFIED [WITH ...] BY o PASSWORD diventa '***'
void one_line(char* out, size_t outsz, const char* s) {
    size_t k = 0;
    bool sp = false, redact = false;
    for (; *s && k + 8 < outsz; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalpha(c) && (k == 0 || !isalnum((unsigned char)s[-1]))) {
            if (!strncasecmp(s, "IDENTIFIED", 10) && !isalnum((unsigned char)s[10])) redact = true;
            else if (!strncasecmp(s, "PASSWORD", 8) && !isalnum((unsigned char)s[8])) redact = true;
        }
        if (c == ';') redact = false;
        if (redact && (c == '\'' || c == '"')) {
            out[k++] = (char)c;
            memcpy(out + k, "***", 3);
            k += 3;
            const char* e = s + 1;                        // fine della stringa ('' e \' dentro)
            while (*e) {
                if (*e == '\\' && e[1]) { e += 2; continue; }
                if (*e == (char)c) { if (e[1] == (char)c) { e += 2; continue; } break; }
                e++;
            }
            if (*e) out[k++] = (char)c;
            s = *e ? e : e - 1;
            redact = false;
            sp = false;
            continue;
        }
        if (isspace(c)) { if (k && !sp) out[k++] = ' '; sp = true; }
        else if (c < 0x20 || c == 0x7f) { k += (size_t)snprintf(out + k, outsz - k, "\\x%02x", c); sp = false; }
        else { out[k++] = (char)c; sp = false; }
    }
    if (*s) { memcpy(out + k, "...", 3); k += 3; }
    out[k] = '\0';
}

void json_error(Response* rs, int status, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
void json_error(Response* rs, int status, const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    rs->status = status;
    rs->body.len = 0;
    one_line(rs->detail, sizeof(rs->detail), msg);
    jb_lit(&rs->body, "{\"ok\":false,\"error\":{\"message\":");
    jb_str(&rs->body, msg);
    jb_lit(&rs->body, "}}");
}

// ── utilità ─────────────────────────────────────────────────────

int url_decode(const char* in, size_t n, char* out, size_t outsz, bool plus_space) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (k + 1 >= outsz) return -1;
        char c = in[i];
        if (c == '%' && i + 2 < n + 0 && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char h[3] = { in[i + 1], in[i + 2], 0 };
            c = (char)strtol(h, NULL, 16);
            i += 2;
        } else if (c == '+' && plus_space) c = ' ';
        if (c == '\0') return -1;          // %00: mai accettato
        out[k++] = c;
    }
    out[k] = '\0';
    return (int)k;
}

// valore di un parametro della query string (decodificato); false se manca
bool query_param(const char* q, const char* name, char* out, size_t outsz) {
    size_t nl = strlen(name);
    while (*q) {
        const char* amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg >= nl && !strncmp(q, name, nl) && (seg == nl || q[nl] == '=')) {
            const char* v = seg == nl ? q + nl : q + nl + 1;
            size_t vl = seg == nl ? 0 : seg - nl - 1;
            return url_decode(v, vl, out, outsz, true) >= 0;
        }
        q += seg + (amp ? 1 : 0);
    }
    return false;
}

// confronto a tempo costante (il token non si indovina misurando i tempi)
bool secret_equal(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char d = (unsigned char)(la != lb);
    for (size_t i = 0; i < la; i++) d |= (unsigned char)(a[i] ^ b[lb ? i % lb : 0]);
    return d == 0;
}

bool valid_ident(const char* s) {
    if (!s[0] || strlen(s) > 63) return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_') return false;
    return true;
}

// ── instradamento ───────────────────────────────────────────────

// "localhost", "127.x.x.x" o "[::1]", con o senza porta
static bool is_loopback_host(const char* h) {
    char name[256];
    snprintf(name, sizeof(name), "%s", h);
    char* colon = name[0] == '[' ? strchr(name, ']') : strrchr(name, ':');
    if (colon && name[0] == '[') colon[1] = '\0';
    else if (colon) *colon = '\0';
    size_t nl = strlen(name);
    if (nl > 10 && !strcasecmp(name + nl - 10, ".localhost")) return true;    // RFC 6761: sempre questa macchina
    return !strcasecmp(name, "localhost") || !strncmp(name, "127.", 4) || !strcmp(name, "[::1]");
}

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
bool sv_server_admin_link(SvServer* s, const char* next, char* out, size_t n) {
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
    snprintf(out, n, "http://%s:%d/.segvault/login?code=%s%s%s", SV_ADMIN_HOST, s->port, code, nx ? "&next=" : "", nx ? next : "");
    return true;
}
// chiave dell'installazione: dal file (64 cifre esadecimali), altrimenti nuova (e salvata, solo il proprietario)
static bool admin_key_load(SvServer* s) {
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

// Difesa dai siti aperti nel browser dell'utente:
// - un'altra pagina può inviare un POST text/plain senza preflight CORS: con un Origin non
//   ammesso la richiesta viene rifiutata prima di eseguire qualsiasi cosa;
// - DNS rebinding (un dominio che punta a 127.0.0.1): senza token l'Host deve essere locale.
static const char* origin_problem(SvServer* s, const Request* rq) {
    if (!s->token && rq->host[0] && !is_loopback_host(rq->host) && !strncmp(s->cfg.bind_addr, "127.", 4))
        return "Host not allowed (the server only answers to localhost)";
    if (!rq->origin[0]) return NULL;                       // non da un browser (curl, app, backend)
    if (s->cors && (!strcmp(s->cors, "*") || !strcmp(s->cors, rq->origin))) return NULL;
    // stessa origine: la pagina è servita da questo server (--static). Non per gli host dei siti (blog.localhost,
    // *.test, siti configurati): le loro pagine contengono codice di terzi (plugin, pacchetti npm, XSS) che non deve
    // poter usare l'API di amministrazione (CR-A2)
    if (rq->site[0]) return "Origin not allowed: the SegVault API does not answer to the pages of a site (use --cors to allow one)";
    const char* o = rq->origin;
    if (!strncmp(o, "http://", 7) && rq->host[0] && !strcasecmp(o + 7, rq->host)) return NULL;
    if (!strncmp(o, "https://", 8) && rq->host[0] && !strcasecmp(o + 8, rq->host)) return NULL;
    return "Origin not allowed (start the server with --cors to allow this web app)";
}

// ── login con utente e password (Authorization: Basic) ─────────

static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    unsigned acc = 0;
    int bits = 0;
    for (; *in && *in != '='; in++) {
        int v = b64v(*in);
        if (v < 0) { if (*in == ' ') continue; return 0; }
        acc = (acc << 6 | (unsigned)v) & 0xFFFFu;        // bastano gli ultimi 16 bit
        bits += 6;
        if (bits >= 8) { bits -= 8; if (n + 1 >= cap) return 0; out[n++] = (char)((acc >> bits) & 0xFF); }
    }
    out[n] = '\0';
    return n;
}

// le credenziali giuste si ricordano per un minuto (l'hash della password è volutamente lento);
// chiave = SHA-256 di "utente:password", mai la password. Una password cambiata smette di valere
// entro un minuto, un utente eliminato subito (la query controlla che esista)
#define LOGIN_CACHE 16
#define LOGIN_TTL_MS (60 * 1000)
// ver: versione degli utenti quando il login è entrato in cache; una modifica qualsiasi (ALTER USER, DROP USER,
// GRANT...) invalida tutte le voci, così una password cambiata non vale più nemmeno per un minuto
static struct { uint8_t key[32]; char user[64]; double until; unsigned long ver; } g_login_cache[LOGIN_CACHE];

// ── tentativi di login sbagliati (P2.6) ─────────────────────────
// Per coppia utente + indirizzo: i primi LOGIN_FREE_FAILS errori non costano niente (errori di battitura), poi
// ogni errore raddoppia l'attesa prima del prossimo tentativo (1 s, 2 s, 4 s, ... fino a 5 minuti). Durante
// l'attesa i tentativi si rifiutano senza calcolare l'hash; un login riuscito azzera il conto.
// Anche per indirizzo da solo (P3.11), con più errori gratis: con 64 voci e solo la coppia utente + indirizzo,
// chi provava password per "root" alternandole con 64 nomi inventati faceva uscire la voce di root dalla
// tabella e il conto ripartiva da zero a ogni giro, senza mai aspettare.
#define LOGIN_FREE_FAILS 5
#define LOGIN_FREE_FAILS_ADDR 20
#define LOGIN_MAX_WAIT_MS (5 * 60 * 1000)

static uint64_t login_key(const char* user, const char* addr) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = user ? user : ""; *p; p++) h = (h ^ (uint8_t)tolower((unsigned char)*p)) * 1099511628211ull;
    h = (h ^ 0xff) * 1099511628211ull;
    for (const char* p = addr ? addr : ""; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h | 1;
}

#define LOGIN_FORGET_MS (15 * 60 * 1000)      // un conto fermo da 15 minuti si dimentica

// chiave del solo indirizzo (un utente che nessuno può chiamare così: '\x01'). Non per la macchina stessa:
// lì girano tutte le app di sviluppo, e una con la password sbagliata in un ciclo bloccherebbe le altre
static bool login_loopback(const char* a) {
    return a && (!strncmp(a, "127.", 4) || !strcmp(a, "::1") || !strncmp(a, "::ffff:127.", 11));
}
static uint64_t login_addr_key(const char* addr) { return login_loopback(addr) ? 0 : login_key("\x01", addr); }

static double login_wait_of(SvServer* s, uint64_t k, double now) {
    for (int i = 0; i < LOGIN_SLOTS; i++)
        if (s->login_fail[i].key == k) return s->login_fail[i].until > now ? s->login_fail[i].until - now : 0;
    return 0;
}

// millisecondi da aspettare prima di poter riprovare (0 = si può): la coppia utente + indirizzo o l'indirizzo
double login_blocked(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    uint64_t ka = login_addr_key(addr);
    double a = login_wait_of(s, login_key(user, addr), now), b = ka ? login_wait_of(s, ka, now) : 0;
    mx_unlock(&s->conn_mx);
    return a > b ? a : b;
}

// conta un errore sulla voce k (creata se manca): free errori gratis, poi l'attesa raddoppia
static void login_count(SvServer* s, uint64_t k, int free_fails, double now) {
    int slot = -1;
    for (int i = 0; i < LOGIN_SLOTS && slot < 0; i++) if (s->login_fail[i].key == k) slot = i;
    if (slot >= 0 && now - s->login_fail[slot].last > LOGIN_FORGET_MS) s->login_fail[slot].fails = 0;
    if (slot < 0) {
        // una voce libera, altrimenti quella meno recente fra le non bloccate: una voce che sta facendo
        // aspettare qualcuno esce solo se lo fanno tutte (servono LOGIN_SLOTS coppie bloccate insieme)
        int best = -1;
        for (int i = 0; i < LOGIN_SLOTS; i++) {
            if (!s->login_fail[i].key) { best = i; break; }
            bool blocking = s->login_fail[i].until > now;
            if (best < 0) { best = i; continue; }
            bool best_blocking = s->login_fail[best].until > now;
            if ((best_blocking && !blocking) || (best_blocking == blocking && s->login_fail[i].last < s->login_fail[best].last)) best = i;
        }
        slot = best;
        memset(&s->login_fail[slot], 0, sizeof(s->login_fail[slot]));
        s->login_fail[slot].key = k;
    }
    int f = ++s->login_fail[slot].fails;
    s->login_fail[slot].last = now;
    if (f >= free_fails) {
        int sh = f - free_fails;
        double wait = sh >= 20 ? LOGIN_MAX_WAIT_MS : 1000.0 * (double)(1u << sh);
        s->login_fail[slot].until = now + (wait > LOGIN_MAX_WAIT_MS ? LOGIN_MAX_WAIT_MS : wait);
    }
}

void login_failed(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    login_count(s, login_key(user, addr), LOGIN_FREE_FAILS, now);
    uint64_t ka = login_addr_key(addr);
    if (ka) login_count(s, ka, LOGIN_FREE_FAILS_ADDR, now);
    mx_unlock(&s->conn_mx);
}

// azzera solo la coppia: il conto dell'indirizzo resta (un account valido non cancella i tentativi sugli altri)
void login_succeeded(SvServer* s, const char* user, const char* addr) {
    uint64_t k = login_key(user, addr);
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_SLOTS; i++) if (s->login_fail[i].key == k) memset(&s->login_fail[i], 0, sizeof(s->login_fail[i]));
    mx_unlock(&s->conn_mx);
}

static bool basic_login(SvServer* s, const char* b64, const char* client, char* user, size_t un, double* wait) {
    char dec[400];
    if (!b64_decode(b64, dec, sizeof(dec))) return false;
    char* colon = strchr(dec, ':');
    if (!colon) return false;
    *colon = '\0';
    uint8_t key[32];
    *colon = ':';
    auth_sha256(dec, strlen(dec), key);
    *colon = '\0';
    unsigned long uver = db_users_version();
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_CACHE; i++)
        if (g_login_cache[i].until > now && g_login_cache[i].ver == uver && !memcmp(g_login_cache[i].key, key, 32) &&
            !strcmp(g_login_cache[i].user, dec)) {
            snprintf(user, un, "%s", dec);
            mx_unlock(&s->conn_mx);
            return true;
        }
    mx_unlock(&s->conn_mx);
    *wait = login_blocked(s, dec, client);
    if (*wait > 0) { memset(colon + 1, 0, strlen(colon + 1)); return false; }   // troppi errori: non si prova nemmeno
    bool ok = db_login(dec, colon + 1);
    memset(colon + 1, 0, strlen(colon + 1));
    if (!ok) {
        login_failed(s, dec, client);
        sleep_ms(300);                           // rallenta i tentativi di indovinare la password
        return false;
    }
    login_succeeded(s, dec, client);
    snprintf(user, un, "%s", dec);
    mx_lock(&s->conn_mx);
    int slot = 0;
    for (int i = 1; i < LOGIN_CACHE; i++) if (g_login_cache[i].until < g_login_cache[slot].until) slot = i;
    memcpy(g_login_cache[slot].key, key, 32);
    snprintf(g_login_cache[slot].user, sizeof(g_login_cache[slot].user), "%s", dec);
    g_login_cache[slot].until = now + LOGIN_TTL_MS;
    g_login_cache[slot].ver = uver;
    mx_unlock(&s->conn_mx);
    return true;
}

// GET /api/v1/metrics: contatori del server e del motore nel formato di testo di Prometheus (0.0.4)
static void metrics_text(SvServer* s, JsonBuf* b) {
    unsigned long long req[SVC_N][6], lat[SVC_N][LAT_N + 1];
    double lsum[SVC_N];
    mx_lock(&s->conn_mx);
    memcpy(req, s->m_req, sizeof(req));
    memcpy(lat, s->m_lat, sizeof(lat));
    memcpy(lsum, s->m_lat_sum, sizeof(lsum));
    mx_unlock(&s->conn_mx);
    SvStats st;
    sv_server_stats(s, &st);
    DbEngineStats es;
    bool eng = db_engine_stats(&es);
    static const char* const CLS[6] = { "1xx", "2xx", "3xx", "4xx", "5xx", "other" };
    jb_lit(b, "# HELP segvault_info SegVault version.\n# TYPE segvault_info gauge\n");
    jb_printf(b, "segvault_info{version=\"%s\"} 1\n", SV_VERSION_STR);
    jb_lit(b, "# HELP segvault_uptime_seconds Seconds since the server started.\n# TYPE segvault_uptime_seconds gauge\n");
    jb_printf(b, "segvault_uptime_seconds %.0f\n", st.uptime_s);
    jb_lit(b, "# HELP segvault_connections Open client connections.\n# TYPE segvault_connections gauge\n");
    jb_printf(b, "segvault_connections %d\n", st.connections);
    jb_lit(b, "# HELP segvault_requests_total Requests served, by service and status class.\n# TYPE segvault_requests_total counter\n");
    for (int i = 0; i < SVC_N; i++)
        for (int k = 0; k < 6; k++)
            if (req[i][k]) jb_printf(b, "segvault_requests_total{service=\"%s\",code=\"%s\"} %llu\n", SVC_NAME[i], CLS[k], req[i][k]);
    jb_lit(b, "# HELP segvault_request_duration_seconds Time to serve a request, by service.\n"
              "# TYPE segvault_request_duration_seconds histogram\n");
    for (int i = 0; i < SVC_N; i++) {
        unsigned long long cum = 0, tot = 0;
        for (int k = 0; k <= LAT_N; k++) tot += lat[i][k];
        if (!tot) continue;
        for (int k = 0; k < LAT_N; k++) {
            cum += lat[i][k];
            jb_printf(b, "segvault_request_duration_seconds_bucket{service=\"%s\",le=\"%g\"} %llu\n", SVC_NAME[i], LAT_LE[k] / 1000.0, cum);
        }
        jb_printf(b, "segvault_request_duration_seconds_bucket{service=\"%s\",le=\"+Inf\"} %llu\n", SVC_NAME[i], tot);
        jb_printf(b, "segvault_request_duration_seconds_sum{service=\"%s\"} %.6f\n", SVC_NAME[i], lsum[i] / 1000.0);
        jb_printf(b, "segvault_request_duration_seconds_count{service=\"%s\"} %llu\n", SVC_NAME[i], tot);
    }
    jb_lit(b, "# HELP segvault_rows_sent_total Rows returned by queries.\n# TYPE segvault_rows_sent_total counter\n");
    jb_printf(b, "segvault_rows_sent_total %lld\n", st.rows_sent);
    if (!eng) return;
    #define MG(name, help, type, fmt, v) jb_printf(b, "# HELP segvault_" name " " help "\n# TYPE segvault_" name " " type "\nsegvault_" name " " fmt "\n", v)
    MG("buffer_pool_frames", "Pages the buffer pool can hold.", "gauge", "%d", es.pool_frames);
    MG("buffer_pool_used_frames", "Pages in the buffer pool now.", "gauge", "%d", es.pool_used);
    MG("buffer_pool_requests_total", "Page requests to the buffer pool.", "counter", "%llu", es.pool_requests);
    MG("buffer_pool_hits_total", "Page requests served from memory.", "counter", "%llu", es.pool_hits);
    MG("buffer_pool_misses_total", "Page requests read from disk.", "counter", "%llu", es.pool_misses);
    MG("buffer_pool_evictions_total", "Pages evicted from the buffer pool.", "counter", "%llu", es.pool_evictions);
    MG("pages_written_total", "Dirty pages written to the data file.", "counter", "%llu", es.pages_written);
    MG("data_file_bytes", "Size of the data file.", "gauge", "%lld", es.db_pages * (long long)es.page_size);
    MG("wal_bytes", "Size of the transaction log.", "gauge", "%lld", es.wal_bytes);
    MG("wal_records_total", "Records written to the transaction log.", "counter", "%llu", es.wal_records);
    MG("checkpoints_total", "Checkpoints of the transaction log.", "counter", "%llu", es.checkpoints);
    MG("lock_waits_total", "Lock requests that had to wait.", "counter", "%llu", es.lock_waits);
    MG("deadlocks_total", "Deadlocks found (one transaction was refused).", "counter", "%llu", es.deadlocks);
    MG("open_transactions", "Transactions open in all sessions.", "gauge", "%d", es.open_transactions);
    MG("databases", "Databases.", "gauge", "%d", es.databases);
    MG("tables", "Tables in all databases.", "gauge", "%d", es.tables);
    #undef MG
}

// percorsi dell'API di SegVault (dopo il prefisso)
static bool api_route(const char* sub) {
    static const char* const R[] = { "/health", "/status", "/metrics", "/query", "/endpoints", "/sessions", "/databases", "/admin-link" };
    for (size_t i = 0; i < sizeof(R) / sizeof(R[0]); i++) {
        size_t l = strlen(R[i]);
        if (!strncmp(sub, R[i], l) && (sub[l] == '\0' || sub[l] == '/')) return true;
    }
    return false;
}

// GET /.segvault/mail/api/events (P4.14): flusso Server-Sent Events, un evento a ogni messaggio salvato o cancellato
// (la pagina della posta si aggiorna subito invece di chiedere ogni 1,5 s). Tiene il thread della connessione (o un
// worker HTTP/2): al massimo MAIL_SSE_MAX flussi insieme, oltre 503 e la pagina torna a chiedere da sé
#define MAIL_SSE_MAX 8
static atomic_int g_mail_sse;
static void mail_events(SvServer* s, Request* rq, Response* rs) {
    if (atomic_fetch_add(&g_mail_sse, 1) >= MAIL_SSE_MAX) {
        atomic_fetch_sub(&g_mail_sse, 1);
        json_error(rs, 503, "too many mail event streams");
        return;
    }
    static const char H[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                            "X-Accel-Buffering: no\r\nConnection: close\r\n\r\nretry: 2000\n\n";
    rs->status = 200;
    rs->close = true;
    rs->streamed = true;
    snprintf(rs->detail, sizeof(rs->detail), "mail events");
    bool ok = send_all(rq->fd, H, sizeof(H) - 1);
    long last = mail_seq(s->mail);
    double ping = now_ms();
    while (ok && !s->stop) {
        long cur = mail_seq(s->mail);
        if (cur != last) {
            last = cur;
            char b[96];
            int n = snprintf(b, sizeof(b), "data: {\"total\":%d,\"seq\":%ld}\n\n", mail_count(s->mail), cur);
            ok = send_all(rq->fd, b, (size_t)n);
            ping = now_ms();
        } else if (now_ms() - ping > 15000) {
            ok = send_all(rq->fd, ": ping\n\n", 8);
            ping = now_ms();
        }
        SvPoll pf = { rq->fd, 1, 0 };                   // il browser ha chiuso (o ha mandato altro): basta
        if (ok && sv_poll(&pf, 1, 50) > 0) break;
    }
    atomic_fetch_sub(&g_mail_sse, 1);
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
// non incorniciabili da altre origini, nessun Referer verso fuori, niente cache
static void admin_headers(Response* rs) {
    char h[2048];
    snprintf(h, sizeof(h), "%.1500sX-Frame-Options: SAMEORIGIN\r\nContent-Security-Policy: frame-ancestors 'self'\r\n"
             "Referrer-Policy: no-referrer\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n", rs->extra_headers ? rs->extra_headers : "");
    set_own_headers(rs, h);
}

static void admin_page(Response* rs, int status, const char* title, const char* msg) {
    rs->status = status;
    rs->content_type = "text/html; charset=utf-8";
    jb_lit(&rs->body, "<!doctype html><meta charset=utf-8><title>SegVault</title><style>body{font:15px system-ui,sans-serif;"
                      "max-width:640px;margin:60px auto;padding:0 20px;color:#222}code{background:#f2f2f2;padding:2px 5px;border-radius:4px}</style><h1>");
    jb_raw(&rs->body, title, strlen(title));
    jb_lit(&rs->body, "</h1><p>");
    jb_raw(&rs->body, msg, strlen(msg));
    jb_lit(&rs->body, "</p>");
}

// GET /.segvault/login?code=...&next=...: un link monouso (sv_server_admin_link) lascia il cookie di sessione
static void admin_login(SvServer* s, Request* rq, Response* rs) {
    char code[64] = "", next[600] = "";
    query_param(rq->query, "code", code, sizeof(code));
    query_param(rq->query, "next", next, sizeof(next));
    if (strcmp(rq->method, "GET") || !code[0] || !admin_code_take(s, code)) {
        admin_page(rs, 403, "This link has expired",
                   "Admin links work once and for 10 minutes. Open the admin pages again from the SegVault app "
                   "(Server panel), or ask the server for a new link: <code>POST /api/v1/admin-link</code> with <code>Authorization: Bearer</code> and the root password.");
        admin_headers(rs);
        return;
    }
    char ck[200];
    if (!admin_cookie_make(s, ck, sizeof(ck))) { json_error(rs, 500, "cannot create the session"); return; }
    if (strncmp(next, "/.segvault/", 11) || strpbrk(next, "\r\n\\") || strstr(next, "//")) snprintf(next, sizeof(next), "/.segvault/");
    char h[1200];
    snprintf(h, sizeof(h), "Set-Cookie: sv_admin=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000%s\r\nLocation: %s\r\n",
             ck, rq->https ? "; Secure" : "", next);
    set_own_headers(rs, h);
    rs->status = 303;
    rs->content_type = "text/plain; charset=utf-8";
    jb_lit(&rs->body, "signed in\n");
    admin_headers(rs);
}

// richieste su SV_ADMIN_HOST: solo da questo computer, solo con il cookie di sessione; le modifiche (POST, DELETE)
// vogliono anche Origin uguale, Sec-Fetch-Site same-origin (se il browser lo manda) e X-SegVault-Admin
static void admin_route(SvServer* s, Request* rq, Response* rs) {
    if (!admin_request(rq)) { json_error(rs, 403, "the SegVault admin pages answer only on this computer"); return; }
    if (!strcmp(rq->path, "/.segvault/login")) { admin_login(s, rq, rs); return; }
    // programmi e test automatici (l'API della posta da Playwright, pytest): il segreto come token. Un browser non
    // aggiunge Authorization da un'altra origine senza preflight, quindi niente CSRF e niente altri controlli
    const char* sec = s->token ? s->token : s->root_pw;
    bool bearer = sec && rq->auth[0] && !strncasecmp(rq->auth, "Bearer ", 7) && secret_equal(rq->auth + 7, sec);
    if (!bearer && (!rq->admin_cookie[0] || !admin_ok(s, rq))) {
        admin_page(rs, 401, "Sign in to SegVault",
                   "Open the admin pages from the SegVault app (Server panel), or use the link printed by "
                   "<code>segvault-server</code> when it starts. A new link: <code>POST /api/v1/admin-link</code> with the root password.");
        admin_headers(rs);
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

static void route(SvServer* s, Request* rq, Response* rs) {
    size_t apl = strlen(s->api);
    bool api = apl && !strncmp(rq->path, s->api, apl) && (rq->path[apl] == '\0' || rq->path[apl] == '/');
    const char* sub = api ? rq->path + apl : NULL;
    // con un sito PHP, /api/v1/utenti di Laravel è del sito: solo i percorsi dell'API restano a SegVault
    if (api && s->php && !api_route(sub)) { api = false; sub = NULL; }
    // P4.12: da un tunnel pubblico solo il sito: né l'API del database né le pagine di amministrazione
    if (rq->tunneled && (api || !strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11))) {
        json_error(rs, 403, "not available through a public share (only the site is shared)");
        return;
    }
    if (api) rs->svc = "api";

    // endpoint salvato: va cercato prima dei controlli (uno pubblico non chiede token né origine)
    bool ep = api && !strncmp(sub, "/endpoints/", 11) && sub[11];
    bool ep_public = false;
    char* ep_sql = NULL;
    char ep_db[128] = "", ep_user[64] = "";
    if (api && !strncmp(sub, "/endpoints", 10) && (sub[10] == '\0' || sub[10] == '/')) {
        query_param(rq->query, "database", ep_db, sizeof(ep_db));
        if (!ep_db[0] && s->default_db) snprintf(ep_db, sizeof(ep_db), "%s", s->default_db);
        if (!ep_db[0] || !valid_ident(ep_db)) { json_error(rs, 400, "add ?database=name (or start the server with --database)"); return; }
    }
    if (ep) {
        const char* name = sub + 11;
        if (!valid_ident(name)) { json_error(rs, 404, "endpoint not found"); return; }
        char err[400];
        int f = endpoint_lookup(s, ep_db, name, &ep_sql, &ep_public, ep_user, sizeof(ep_user), err, sizeof(err));
        if (f == -2) { json_error(rs, 403, "endpoint '%s': %s", name, err); return; }
        if (f < 0) { json_error(rs, 404, "%s", err); return; }
        if (f == 0) { json_error(rs, 404, "endpoint '%s' not found in database '%s'", name, ep_db); return; }
    }

    const char* bad_origin = api && !ep_public ? origin_problem(s, rq) : NULL;
    if (bad_origin) { free(ep_sql); json_error(rs, 403, "%s", bad_origin); return; }

    if (!strcmp(rq->method, "OPTIONS") && (api || !s->php)) {   // preflight CORS (con PHP lo gestisce lo script)
        rs->status = 204;
        free(ep_sql);
        rs->extra_headers = ep_public ?
                            "Access-Control-Allow-Origin: *\r\n"
                            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: Content-Type\r\n"
                            "Access-Control-Max-Age: 600\r\n" :
                            "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: Content-Type, Authorization, X-SegVault-Session\r\n"
                            "Access-Control-Max-Age: 600\r\n";
        return;
    }
    if (api && !strcmp(sub, "/health")) {
        rs->status = 200;
        jb_lit(&rs->body, "{\"ok\":true,\"server\":\"SegVault\",\"version\":\"" SV_VERSION_STR "\"}");
        return;
    }
    if (api && !ep_public) {
        // token = accesso completo; utente e password (Basic) = i permessi di quell'utente
        const char* a = rq->auth;
        const char* secret = s->token ? s->token : s->root_pw;
        bool bearer = secret && !strncasecmp(a, "Bearer ", 7) && secret_equal(a + 7, secret);
        // P4.21: password di root senza token: l'API da un altro utente del sistema (sicuro: la connessione è sua)
        // vuole la password come token; lo stesso utente, o chi non si riconosce (Windows), come prima
        bool other_user = s->root_pw && !s->token && !bearer && rq->client && rq->peer_local_port > 0 &&
                          peer_same_user(-1, false, rq->client, rq->client_port, rq->peer_local_port) == 0;
        // 2026-12-06: dal browser (Origin, o Sec-Fetch-Site diverso da "none") con la password di root ci vuole la
        // credenziale anche dallo stesso utente del sistema: un browser lo è, e la pagina può essere il sito alla radice
        // di localhost (la cartella web), il cui JavaScript (un plugin, un pacchetto npm, un XSS) leggeva e scriveva ogni
        // database con una fetch della stessa origine. I programmi (curl, script, backend) non mandano queste
        // intestazioni: per loro vale ancora il proprietario. Modalità aperta (--open): come prima
        bool browser = rq->origin[0] || (rq->fetch_site[0] && strcasecmp(rq->fetch_site, "none"));
        if (browser && s->root_pw && !s->token && !bearer) other_user = true;
        if (!strncasecmp(a, "Basic ", 6)) {
            double wait = 0;
            if (!basic_login(s, a + 6, rq->client, rq->user, sizeof(rq->user), &wait)) {
                if (wait > 0) {
                    static _Thread_local char ra[48];
                    snprintf(ra, sizeof(ra), "Retry-After: %.0f\r\n", wait / 1000.0 + 0.999);
                    rs->extra_headers = ra;
                    json_error(rs, 429, "too many wrong passwords for this user: try again in %.0f s", wait / 1000.0 + 0.999);
                } else {
                    rs->extra_headers = "WWW-Authenticate: Basic realm=\"SegVault\"\r\n";
                    json_error(rs, 401, "wrong user or password");
                }
                free(ep_sql);
                return;
            }
        } else if (!bearer && (s->token || s->cfg.require_login || rq->site[0] || other_user)) {
            // sull'indirizzo di un sito l'API chiede sempre una credenziale, anche senza --token / --users (CR-A2):
            // la modalità aperta vale solo per l'indirizzo del server (localhost), non per le pagine dei siti
            if (rq->site[0] && !s->token && !s->cfg.require_login && !other_user) {
                json_error(rs, 403, "the SegVault API is not available on a site's address: use http://localhost:%d%s", s->port, s->api);
                free(ep_sql);
                return;
            }
            rs->extra_headers = s->cfg.require_login ? "WWW-Authenticate: Basic realm=\"SegVault\"\r\n" : "WWW-Authenticate: Bearer\r\n";
            json_error(rs, 401, s->cfg.require_login ? "log in: send \"Authorization: Basic base64(user:password)\"%s"
                                                     : other_user ? "this server has a root password and the request comes from a browser "
                                                                    "or another user of the computer: send \"Authorization: Bearer <root password>\"%s"
                                                     : "missing or wrong token (send \"Authorization: Bearer <token>\")%s",
                       s->token && s->cfg.require_login ? " or the token" : "");
            free(ep_sql);
            return;
        }
    }
    if (api) {
        rs->svc = "api";
        rs->extra_headers = "Cache-Control: no-store\r\n";
        if (!strcmp(sub, "/status")) {
            SvStats st;
            sv_server_stats(s, &st);
            rs->status = 200;
            jb_printf(&rs->body, "{\"ok\":true,\"version\":\"" SV_VERSION_STR "\",\"uptime_s\":%.0f,\"requests\":%lld,"
                      "\"errors\":%lld,\"rows_sent\":%lld,\"connections\":%d,\"busy\":%s,\"timeout_ms\":%d}",
                      st.uptime_s, st.requests, st.errors, st.rows_sent, st.connections, st.busy ? "true" : "false",
                      s->cfg.timeout_ms);
            return;
        }
        if (!strcmp(sub, "/metrics")) {                     // formato di testo di Prometheus (P2.12)
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            metrics_text(s, &rs->body);
            rs->status = 200;
            rs->content_type = "text/plain; version=0.0.4; charset=utf-8";
            return;
        }
        if (ep) {
            if (strcmp(rq->method, "GET") && strcmp(rq->method, "POST")) { free(ep_sql); json_error(rs, 405, "use GET or POST"); return; }
            if (ep_public) rs->extra_headers = "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n";
            handle_endpoint(s, rq, rs, sub + 11, ep_db, ep_sql, ep_user);
            free(ep_sql);
            return;
        }
        if (!strcmp(sub, "/endpoints")) {
            if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
            handle_endpoint_list(s, rq, rs, ep_db);
            return;
        }
        if (!strncmp(sub, "/sessions", 9) && (sub[9] == '\0' || sub[9] == '/')) {
            handle_sessions(s, rq, rs, sub + 9);
            return;
        }
        if (!strcmp(sub, "/query")) {
            if (strcmp(rq->method, "POST")) { json_error(rs, 405, "use POST"); return; }
            handle_query(s, rq, rs);
            return;
        }
        if (!strcmp(sub, "/admin-link")) {                 // un link monouso per le pagine di amministrazione
            if (strcmp(rq->method, "POST")) { json_error(rs, 405, "use POST"); return; }
            if (!client_is_local(rq)) { json_error(rs, 403, "admin links are given only to this computer"); return; }
            // sempre con il segreto (anche dallo stesso utente del sistema: un browser lo è, e il JavaScript di un sito su
            // localhost non deve poter entrare nelle pagine di amministrazione); senza segreto (--open) come il resto
            const char* sec = s->token ? s->token : s->root_pw;
            if (sec && !(rq->auth[0] && !strncasecmp(rq->auth, "Bearer ", 7) && secret_equal(rq->auth + 7, sec))) {
                rs->extra_headers = "WWW-Authenticate: Bearer\r\n";
                json_error(rs, 401, "send \"Authorization: Bearer <root password or token>\" (file root-password of the data folder)");
                return;
            }
            char url[400];
            if (!sv_server_admin_link(s, NULL, url, sizeof(url))) { json_error(rs, 500, "cannot create the link"); return; }
            rs->status = 200;
            rs->content_type = "application/json";
            jb_lit(&rs->body, "{\"ok\":true,\"url\":");
            jb_str(&rs->body, url);
            jb_lit(&rs->body, ",\"valid_seconds\":600}");
            return;
        }
        if (!strncmp(sub, "/databases", 10) && (sub[10] == '\0' || sub[10] == '/')) {
            if (strcmp(rq->method, "GET") && strcmp(rq->method, "HEAD")) { json_error(rs, 405, "use GET"); return; }
            handle_catalog(s, rq->user, sub + 10, rs);
            return;
        }
        json_error(rs, 404, "unknown endpoint %s", rq->path);
        return;
    }
    if (rq->admin_host) { admin_route(s, rq, rs); return; }
    // le vecchie URL delle pagine di amministrazione (http://localhost:PORTA/.segvault/...): un rimando alla loro origine,
    // mai dati. Sugli host dei siti /.segvault è un percorso come un altro del sito
    if ((!strcmp(rq->path, "/.segvault") || !strncmp(rq->path, "/.segvault/", 11)) && admin_moved(s, rq, rs, rq->path)) return;
    if (no_site_here(rq)) { no_site_page(s, rq, rs); return; }   // NOME.localhost senza quel sito: non il cruscotto
    if (rq->root) { handle_web(s, rq, rs); return; }
    if (!strcmp(rq->path, "/") && admin_moved(s, rq, rs, "/.segvault/")) return;
    if (apl) json_error(rs, 404, "not found (the API is under %s)", s->api);
    else json_error(rs, 404, "not found");
}

// ── lettura della richiesta ─────────────────────────────────────

void set_timeout(sock_t fd, int ms) {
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

// valore di un'intestazione senza spazi intorno; false se non entra in out (troncato: la richiesta va
// rifiutata con 431, mai usata con un valore tagliato)
// valore del cookie name dall'intestazione Cookie ("a=1; sv_admin=...; b=2"); niente se manca o è troppo lungo
static void cookie_value(const char* v, const char* name, char* out, size_t outsz) {
    size_t nl = strlen(name);
    for (const char* c = v; *c; ) {
        while (*c == ' ' || *c == '\t' || *c == ';') c++;
        size_t k = strcspn(c, ";");
        if (k > nl && !strncmp(c, name, nl) && c[nl] == '=') {
            size_t vl = k - nl - 1;
            while (vl && (c[nl + 1 + vl - 1] == ' ' || c[nl + 1 + vl - 1] == '\r' || c[nl + 1 + vl - 1] == '\n')) vl--;
            if (vl < outsz) { memcpy(out, c + nl + 1, vl); out[vl] = '\0'; }
            return;
        }
        c += k;
    }
}

static bool header_value(const char* line, char* out, size_t outsz) {
    while (*line == ' ' || *line == '\t') line++;
    size_t l = strlen(line);
    while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) l--;
    bool fits = l < outsz;
    if (!fits) l = outsz - 1;
    memcpy(out, line, l);
    out[l] = '\0';
    return fits;
}

// nome di un'intestazione: token di RFC 9110 (niente spazi: "Transfer-Encoding : chunked" è un'altra cosa
// per ogni proxy, la via del request smuggling)
static bool header_name_ok(const char* n) {
    if (!*n) return false;
    for (; *n; n++) {
        unsigned char c = (unsigned char)*n;
        if (!(isalnum(c) || strchr("!#$%&'*+-.^_`|~", c))) return false;
    }
    return true;
}

// Accept-Encoding: "gzip, deflate, br" / "gzip;q=0.5" / "*;q=0.1" / "gzip;q=0" (= rifiutato)
static bool accepts_gzip(const char* v) {
    while (*v) {
        while (*v == ' ' || *v == ',') v++;
        const char* tok = v;
        while (*v && *v != ',' && *v != ';' && *v != ' ') v++;
        size_t tl = (size_t)(v - tok);
        double q = 1.0;
        while (*v && *v != ',') {
            if ((*v == 'q' || *v == 'Q') && v[1] == '=') q = atof(v + 2);
            v++;
        }
        if (((tl == 4 && !strncasecmp(tok, "gzip", 4)) || (tl == 1 && *tok == '*')) && q > 0) return true;
    }
    return false;
}

// 0 = ok, -1 = connessione chiusa / errore, altrimenti codice HTTP d'errore
static int parse_head(SvServer* s, char* head, Request* rq) {
    char* line_end = strstr(head, "\r\n");
    if (!line_end) return 400;
    *line_end = '\0';
    // destinazione oltre 8 KB: 414 (prima veniva tagliata a 4095 byte, la query string a 2047)
    {
        const char* sp1 = strchr(head, ' ');
        const char* t0 = sp1 ? sp1 + 1 : NULL;
        while (t0 && *t0 == ' ') t0++;
        size_t tl = t0 ? strcspn(t0, " ") : 0;
        if (tl >= sizeof(rq->uri)) return 414;
    }
    char target[8192];                          // (sullo stack: un buffer per thread costava a ogni connessione, P2.16)
    char version[16];
    if (sscanf(head, "%15s %8191s %15s", rq->method, target, version) != 3) return 400;
    if (strncmp(version, "HTTP/1.", 7)) return 400;
    rq->http10 = !strcmp(version, "HTTP/1.0");
    rq->keep_alive = !rq->http10;
    snprintf(rq->uri, sizeof(rq->uri), "%s", target);
    char* qm = strchr(target, '?');
    if (qm) { *qm = '\0'; snprintf(rq->query, sizeof(rq->query), "%s", qm + 1); }
    if (strlen(target) >= sizeof(rq->path)) return 414;
    if (target[0] != '/' || url_decode(target, strlen(target), rq->path, sizeof(rq->path), false) < 0) return 400;

    char* p = line_end + 2;
    while (*p) {
        char* e = strstr(p, "\r\n");
        if (!e) break;
        *e = '\0';
        char* colon = strchr(p, ':');
        if (!colon) return 400;                                  // riga senza ':'
        {
            *colon = '\0';
            if (!header_name_ok(p)) return 400;
            const char* v = colon + 1;
            char val[512];
            header_value(v, val, sizeof(val));
            if (!strcasecmp(p, "Content-Length")) {
                char* end;
                unsigned long long cl = strtoull(val, &end, 10);
                if (end == val || *end || val[0] == '-') return 400;
                if (rq->has_length && cl != rq->content_length) return 400;   // due valori diversi: richiesta ambigua
                rq->has_length = true;
                rq->content_length = (size_t)cl;
                if (cl > s->cfg.max_body) return 413;
            } else if (!strcasecmp(p, "Transfer-Encoding")) {
                if (strcasecmp(val, "chunked")) return 501;      // gzip, deflate, ...: non supportati
                if (rq->chunked) return 400;
                rq->chunked = true;
            }
            else if (!strcasecmp(p, "Connection")) {
                // "close", "keep-alive", "Upgrade", "keep-alive, Upgrade" (Firefox)
                for (const char* t = val; *t; ) {
                    while (*t == ' ' || *t == ',') t++;
                    size_t tl = strcspn(t, ", ");
                    if (tl == 5 && !strncasecmp(t, "close", 5)) rq->keep_alive = false;
                    else if (tl == 10 && !strncasecmp(t, "keep-alive", 10)) rq->keep_alive = true;
                    else if (tl == 7 && !strncasecmp(t, "upgrade", 7)) rq->upgrade = true;
                    t += tl;
                }
            }
            else if (!strcasecmp(p, "Content-Type"))  { if (!header_value(v, rq->content_type, sizeof(rq->content_type))) return 431; }
            else if (!strcasecmp(p, "Authorization")) { if (!header_value(v, rq->auth, sizeof(rq->auth))) return 431; }
            else if (!strcasecmp(p, "X-SegVault-Session")) { if (!header_value(v, rq->session, sizeof(rq->session))) return 431; }
            else if (!strcasecmp(p, "Origin"))        { if (!header_value(v, rq->origin, sizeof(rq->origin))) return 431; }
            else if (!strcasecmp(p, "Cookie"))        cookie_value(v, "sv_admin", rq->admin_cookie, sizeof(rq->admin_cookie));
            else if (!strcasecmp(p, "Sec-Fetch-Site")) header_value(v, rq->fetch_site, sizeof(rq->fetch_site));
            else if (!strcasecmp(p, "X-SegVault-Admin")) rq->admin_hdr = true;
            else if (!strcasecmp(p, "Host"))          { if (!header_value(v, rq->host, sizeof(rq->host))) return 431; }
            else if (!strcasecmp(p, "Range"))         { if (!header_value(v, rq->range, sizeof(rq->range))) return 431; }
            else if (!strcasecmp(p, "If-None-Match")) header_value(v, rq->if_none_match, sizeof(rq->if_none_match));   // solo cache: tagliato = nessuna corrispondenza
            else if (!strcasecmp(p, "If-Modified-Since")) header_value(v, rq->if_modified_since, sizeof(rq->if_modified_since));
            else if (!strcasecmp(p, "Accept-Encoding")) rq->accept_gzip = accepts_gzip(val);
            // P4.12: un tunnel pubblico entra da 127.0.0.1 (cloudflared, ngrok sullo stesso computer): le sue richieste
            // sono di Internet. Cloudflare aggiunge Cf-Connecting-Ip / Cf-Ray; ngrok e gli altri X-Forwarded-For con
            // l'indirizzo del visitatore. Falsificarle da qui fa solo perdere accesso
            else if (!strcasecmp(p, "Cf-Connecting-Ip") || !strcasecmp(p, "Cf-Ray")) rq->tunneled = true;
            else if (!strcasecmp(p, "X-Forwarded-For")) {
                const char* f = val;
                while (*f == ' ') f++;
                if (*f && strncmp(f, "127.", 4) && strncmp(f, "::1", 3) && strncasecmp(f, "localhost", 9)) rq->tunneled = true;
            }
        }
        p = e + 2;
    }
    // Content-Length e chunked insieme: due lunghezze possibili, la via del "request smuggling"
    if (rq->chunked && rq->has_length) return 400;
    if (!strcmp(rq->method, "POST") && !rq->has_length && !rq->chunked) return 411;
    return 0;
}


// legge finché in buf c'è almeno need byte; false su chiusura/timeout
// il buffer cresce con i dati arrivati (al massimo raddoppiando), non subito fino a need: 64 richieste che
// dichiarano 16 MB senza mandarli non riservano più 1 GB
bool fill(sock_t fd, InBuf* in, size_t need, atomic_int* stop) {
    double t0 = now_ms();
    size_t len0 = in->len;
    while (in->len < need) {
        if (*stop) return false;
        // corpo che arriva più piano di MIN_BODY_RATE (dopo BODY_GRACE_MS): la connessione si chiude, non
        // tiene un posto per minuti mandando un byte ogni tanto (slowloris sul corpo, P2.4)
        double el = now_ms() - t0;
        if (el > BODY_GRACE_MS && (double)(in->len - len0) < (el / 1000.0) * MIN_BODY_RATE) return false;
        if (in->cap < in->len + 4097) {                    // almeno 4 KB liberi, al massimo 1 MB oltre i dati
            size_t nc = in->cap ? in->cap * 2 : 8192;
            if (nc > in->len + 1 + (1u << 20)) nc = in->len + 1 + (1u << 20);
            if (nc < in->len + 4097) nc = in->len + 4097;
            char* nd = realloc(in->data, nc);
            if (!nd) return false;
            in->data = nd;
            in->cap = nc;
        }
        size_t room = in->cap - 1 - in->len;
        int r = (int)recv(fd, in->data + in->len, room > (1u << 30) ? (1 << 30) : (int)room, 0);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            return false;
        }
        in->len += (size_t)r;
    }
    in->data[in->len] = '\0';
    return true;
}

// ── corpi grandi su disco (P2.4) ────────────────────────────────
// Un corpo oltre SPOOL_MIN non viene accumulato in memoria: arriva a blocchi in un file temporaneo già
// cancellato (nessun nome resta su disco), poi chi lo usa (FastCGI, CGI, proxy, API) lo legge da una mappa in
// sola lettura del file. Le pagine sono cache del file, non memoria del processo: 64 upload da 100 MB non
// costano 6,4 GB di RSS. La mappa termina con un '\0' come il corpo in memoria (alcune API lo leggono come C
// string).
#define SPOOL_MIN ((size_t)1 << 20)

typedef struct {
    char*  map;
    size_t maplen;
#ifdef _WIN32
    HANDLE file, mapping;
#endif
} Spool;

static void spool_free(Spool* sp) {
    if (!sp->map) return;
#ifdef _WIN32
    UnmapViewOfFile(sp->map);
    CloseHandle(sp->mapping);
    CloseHandle(sp->file);
#else
    munmap(sp->map, sp->maplen);
#endif
    memset(sp, 0, sizeof(*sp));
}

#ifndef _WIN32
static bool write_full(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}
#endif

// legge il corpo di cl byte: i primi `have` sono già in `pre`, il resto arriva da fd. false = connessione
// chiusa, troppo lenta (MIN_BODY_RATE) o errore del file temporaneo
static bool spool_body(sock_t fd, const char* pre, size_t have, size_t cl, atomic_int* stop, Spool* sp) {
    memset(sp, 0, sizeof(*sp));
    if (have > cl) have = cl;
#ifdef _WIN32
    char dir[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "svb", 0, path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (f == INVALID_HANDLE_VALUE) { DeleteFileA(path); return false; }
    #define SPOOL_WRITE(buf, n) (WriteFile(f, (buf), (DWORD)(n), &wr, NULL) && wr == (DWORD)(n))
    DWORD wr;
#else
    const char* td = getenv("TMPDIR");
    char path[1100];
    snprintf(path, sizeof(path), "%s/segvault-body-XXXXXX", td && td[0] == '/' ? td : "/tmp");
    int f = mkostemp(path, O_CLOEXEC);
    if (f < 0) return false;
    unlink(path);                                   // nessun nome: il file sparisce con l'ultimo descrittore
    #define SPOOL_WRITE(buf, n) (write_full(f, (buf), (n)))
#endif
    bool ok = have == 0 || SPOOL_WRITE(pre, have);
    size_t got = have;
    double t0 = now_ms();
    // P2.16: dal heap, non per thread (i _Thread_local grandi si azzeravano in ogni thread nuovo: ~200 KB per connessione)
    enum { CHUNK = 64 * 1024 };
    char* chunk = got < cl ? malloc(CHUNK) : NULL;
    if (got < cl && !chunk) ok = false;
    while (ok && got < cl) {
        if (*stop) { ok = false; break; }
        double el = now_ms() - t0;
        if (el > BODY_GRACE_MS && (double)(got - have) < (el / 1000.0) * MIN_BODY_RATE) { ok = false; break; }
        size_t want = cl - got < CHUNK ? cl - got : CHUNK;
        int r = (int)recv(fd, chunk, (int)want, 0);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            ok = false;
            break;
        }
        ok = SPOOL_WRITE(chunk, (size_t)r);
        got += (size_t)r;
    }
    free(chunk);
    ok = ok && SPOOL_WRITE("", 1);                  // il '\0' finale
    #undef SPOOL_WRITE
    if (ok) {
        sp->maplen = cl + 1;
#ifdef _WIN32
        sp->file = f;
        sp->mapping = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
        sp->map = sp->mapping ? (char*)MapViewOfFile(sp->mapping, FILE_MAP_READ, 0, 0, sp->maplen) : NULL;
        if (!sp->map) { if (sp->mapping) CloseHandle(sp->mapping); ok = false; }
#else
        void* m = mmap(NULL, sp->maplen, PROT_READ, MAP_SHARED, f, 0);
        if (m == MAP_FAILED) ok = false;
        else sp->map = (char*)m;
        close(f);                                   // la mappa tiene vivo il file
#endif
    }
    if (!ok) {
#ifdef _WIN32
        CloseHandle(f);
#else
        if (!sp->map) close(f);
#endif
        memset(sp, 0, sizeof(*sp));
    }
    return ok;
}

// una voce del registro (richieste HTTP, query del protocollo MySQL, messaggi della posta)
void log_entry(SvServer* s, const char* client, const char* svc, const char* method, const char* path,
                      const char* detail, const char* user, int status, double ms, long long rows) {
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    int sv = SVC_OTHER;
    for (int i = 0; i < SVC_N; i++) if (!strcmp(svc, SVC_NAME[i])) sv = i;
    int cls = status >= 100 && status < 600 ? status / 100 - 1 : 5;
    int lb = 0;
    while (lb < LAT_N && ms > LAT_LE[lb]) lb++;
    mx_lock(&s->conn_mx);
    s->n_requests++;
    if (status >= 400) s->n_errors++;
    s->n_rows += rows;
    s->m_req[sv][cls]++;
    s->m_lat[sv][lb]++;
    s->m_lat_sum[sv] += ms;
    SvLogEntry* e = &s->log[(s->n_requests - 1) % SV_LOG_MAX];
    memset(e, 0, sizeof(*e));
    e->seq = s->n_requests;
    strftime(e->when, sizeof(e->when), "%H:%M:%S", &tmv);
    snprintf(e->method, sizeof(e->method), "%.7s", method);
    one_line(e->path, sizeof(e->path), path);
    snprintf(e->client, sizeof(e->client), "%s", client);
    one_line(e->detail, sizeof(e->detail), detail);
    snprintf(e->user, sizeof(e->user), "%s", user ? user : "");
    snprintf(e->svc, sizeof(e->svc), "%s", svc);
    e->status = status;
    e->ms = ms;
    long long sec = (long long)((now_ms() - s->started_ms) / 1000.0);
    SvBucket* b = &s->series[sec % SV_SERIES_MAX];
    if (b->sec != sec) { memset(b, 0, sizeof(*b)); b->sec = sec; }
    b->requests++;
    if (status >= 400) b->errors++;
    b->total_ms += ms;
    if (ms > b->max_ms) b->max_ms = ms;
    b->rows += rows;
    mx_unlock(&s->conn_mx);
    // le richieste HTTP hanno già la loro riga su stderr; query MySQL e messaggi della posta qui
    if (!s->cfg.quiet && (!strcmp(svc, "mysql") || !strcmp(svc, "mail"))) {
        char one[200];
        one_line(one, sizeof(one), path);
        fprintf(stderr, "[%s] %s %s -> %s (%.1f ms)\n", svc, client, one, detail, ms);
    }
}

static void log_request(SvServer* s, const char* client, const Request* rq, const Response* rs, double ms) {
    log_entry(s, client, rs->svc ? rs->svc : "web", rq->method, rq->path, rs->detail, rq->user, rs->status, ms, rs->rows);
}

// posizione di "\r\n" in in->data a partire da pos (i dati possono contenere byte zero)
static size_t find_crlf(const InBuf* in, size_t pos) {
    for (size_t i = pos; i + 1 < in->len; i++) if (in->data[i] == '\r' && in->data[i + 1] == '\n') return i;
    return (size_t)-1;
}

// corpo "Transfer-Encoding: chunked" che inizia a in->data[pos]: decodificato in out,
// *end = primo byte dopo il corpo. 0 = ok, -1 = connessione chiusa, altrimenti codice HTTP
static int read_chunked(SvServer* s, Conn* c, InBuf* in, size_t pos, JsonBuf* out, size_t* end) {
    for (;;) {
        size_t le;
        while ((le = find_crlf(in, pos)) == (size_t)-1) {
            if (in->len - pos > 1024) return 400;               // riga della dimensione troppo lunga
            if (!fill(c->fd, in, in->len + 1, &s->stop)) return -1;
        }
        char* q = in->data + pos;
        size_t size = 0;
        int digits = 0;
        for (; q < in->data + le && isxdigit((unsigned char)*q); q++, digits++) {
            if (digits >= 15) return 413;
            size = size * 16 + (size_t)(isdigit((unsigned char)*q) ? *q - '0' : (tolower((unsigned char)*q) - 'a' + 10));
        }
        if (!digits || (q < in->data + le && *q != ';' && *q != ' ' && *q != '\t')) return 400;   // ";estensione" ignorata
        pos = le + 2;
        if (size == 0) {                                        // ultimo pezzo: eventuali trailer, poi riga vuota
            for (;;) {
                while ((le = find_crlf(in, pos)) == (size_t)-1) {
                    if (in->len - pos > s->max_header) return 431;
                    if (!fill(c->fd, in, in->len + 1, &s->stop)) return -1;
                }
                bool empty = le == pos;
                pos = le + 2;
                if (empty) break;
            }
            *end = pos;
            return 0;
        }
        if (out->len + size > s->cfg.max_body) return 413;
        if (!fill(c->fd, in, pos + size + 2, &s->stop)) return -1;
        if (in->data[pos + size] != '\r' || in->data[pos + size + 1] != '\n') return 400;
        jb_raw(out, in->data + pos, size);
        if (out->oom) return 413;
        pos += size + 2;
    }
}


// ── reverse proxy (siti --site nome=http://host:porta) ─────────

static bool hop_header(const char* line, size_t nl) {
    static const char* const H[] = { "Connection", "Keep-Alive", "Proxy-Connection", "Transfer-Encoding", "Content-Length",
                                     "TE", "Trailer", "Upgrade", "Proxy", "X-Forwarded-For", "X-Forwarded-Proto",
                                     "X-Forwarded-Host", "X-Forwarded-Port", "X-Real-IP" };
    for (size_t i = 0; i < sizeof(H) / sizeof(H[0]); i++)
        if (strlen(H[i]) == nl && !strncasecmp(line, H[i], nl)) return true;
    return false;
}

static void proxy_log(SvServer* s, Conn* c, Request* rq, int status, double t0, const char* detail) {
    Response lr = { .status = status, .svc = "proxy" };
    snprintf(lr.detail, sizeof(lr.detail), "%s", detail);
    double ms = now_ms() - t0;
    if (!s->cfg.quiet) {
        char lh[200], lu[300];
        one_line(lh, sizeof(lh), rq->host);
        one_line(lu, sizeof(lu), rq->uri);
        fprintf(stderr, "[segvault-server] %s %s %s%s -> %d (proxy, %.1f ms)\n", c->client, rq->method, lh, lu, status, ms);
    }
    log_request(s, c->client, rq, &lr, ms);
}

// true = la connessione del client resta aperta per la prossima richiesta
static bool proxy_request(SvServer* s, Conn* c, InBuf* in, Request* rq, size_t used, double t0) {
    const Site* st = rq->proxy;
    JsonBuf h = {0};
    jb_printf(&h, "%s %s HTTP/1.1\r\n", rq->method, rq->uri);
    char upgrade[128] = "", xff[512] = "";
    for (char* line = rq->headers; line && *line; ) {
        char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        char* colon = memchr(line, ':', l);
        if (colon && colon > line) {
            size_t nl = (size_t)(colon - line);
            if (nl == 7 && !strncasecmp(line, "Upgrade", 7)) {
                const char* v = colon + 1;
                while (*v == ' ') v++;
                snprintf(upgrade, sizeof(upgrade), "%.*s", (int)(line + l - v), v);
            }
            if (nl == 15 && !strncasecmp(line, "X-Forwarded-For", 15)) {
                const char* v = colon + 1;
                while (*v == ' ') v++;
                snprintf(xff, sizeof(xff), "%.*s, ", (int)(line + l - v) > 400 ? 400 : (int)(line + l - v), v);
            }
            if (!hop_header(line, nl)) { jb_raw(&h, line, l); jb_lit(&h, "\r\n"); }
        }
        line = e ? e + 2 : NULL;
    }
    jb_printf(&h, "X-Forwarded-For: %s%s\r\nX-Forwarded-Proto: %s\r\nX-Real-IP: %s\r\n", xff, c->client,
              rq->https ? "https" : "http", c->client);
    if (rq->host[0]) jb_printf(&h, "X-Forwarded-Host: %s\r\n", rq->host);
    jb_printf(&h, "X-Forwarded-Port: %d\r\n", rq->https ? rq->https_port : s->port);
    if (rq->body_len || rq->has_length) jb_printf(&h, "Content-Length: %llu\r\n", (unsigned long long)rq->body_len);
    bool up = rq->upgrade && upgrade[0];
    if (up) jb_printf(&h, "Connection: Upgrade\r\nUpgrade: %s\r\n\r\n", upgrade);
    else jb_lit(&h, "Connection: close\r\n\r\n");
    if (h.oom) { free(h.data); return false; }

    // con un Upgrade il client può aver già mandato i primi messaggi: vanno al backend
    const char* early = up && in->len > used ? in->data + used : NULL;
    size_t early_len = early ? in->len - used : 0;
    PxResult pr;
    char err[256] = "";
    // la risposta del backend non ha limiti di tempo per il client (eventi, download lenti)
    set_timeout(c->fd, 0);
    int r = px_forward(c->fd, st->phost, st->pport, h.data, h.len, rq->body, rq->body_len, early, early_len,
                       !strcmp(rq->method, "HEAD"), rq->keep_alive && !s->stop, &s->stop, &pr, err, sizeof(err));
    set_timeout(c->fd, IDLE_TIMEOUT_MS);
    free(h.data);
    char detail[300];
    if (r < 0) {
        Response rs = {0};
        rs.close = !rq->keep_alive || s->stop;
        JsonBuf* b = &rs.body;
        page_start(b, "502 Bad Gateway");
        jb_lit(b, "<h1>The dev server is not answering</h1><p class=\"sub\">");
        html_esc(b, rq->site);
        jb_printf(b, " is served by <code>http://%s:%d</code>: ", st->phost, st->pport);
        html_esc(b, err);
        jb_lit(b, ".</p><p>Start it (for example <code>npm run dev</code>, <code>php artisan serve</code>, "
                  "<code>python manage.py runserver</code>) and reload this page.</p></main></body></html>");
        rs.status = 502;
        rs.content_type = "text/html; charset=utf-8";
        rs.extra_headers = "Cache-Control: no-store\r\nRetry-After: 1\r\n";
        bool sent = send_response(s, c->fd, rq, &rs);
        free(rs.body.data);
        snprintf(detail, sizeof(detail), "proxy %s:%d: %s", st->phost, st->pport, err);
        proxy_log(s, c, rq, 502, t0, detail);
        if (up) in->len = used;                 // i byte in anticipo non servono più
        return sent && !rs.close && !up;
    }
    snprintf(detail, sizeof(detail), "proxy %s:%d%s", st->phost, st->pport, pr.status == 101 ? " (websocket)" : "");
    proxy_log(s, c, rq, pr.status, t0, detail);
    if (pr.status == 101) in->len = used;
    return pr.keep_alive && !s->stop;
}

// risponde a una richiesta della connessione; false = connessione da chiudere
static bool serve_one(SvServer* s, Conn* c, InBuf* in) {
    // intestazione: fino a \r\n\r\n, entro HEADER_DEADLINE_MS dal primo byte (un client che manda un byte
    // ogni 14 s non tiene più occupato un posto per sempre: slowloris)
    char* hend = NULL;
    double hfirst = in->len ? now_ms() : 0;
    // keep-alive in attesa della prossima richiesta: con il budget HTTP pieno la si può chiudere (take_slot, P2.16)
    bool idle = !in->len && c->slot >= 0 && s->conn_idle;
    if (idle) atomic_store(&s->conn_idle[c->slot], (long long)now_ms() + 1);
    while (!(hend = in->data ? strstr(in->data, "\r\n\r\n") : NULL)) {
        bool late = hfirst > 0 && now_ms() - hfirst > HEADER_DEADLINE_MS;
        if (in->len >= s->max_header || late) {
            Response rs = { .close = true };
            if (late) json_error(&rs, 408, "request headers not received in time");
            else json_error(&rs, 431, "request headers too large");
            send_response(s, c->fd, NULL, &rs);
            free(rs.body.data);
            return false;
        }
        bool got = fill(c->fd, in, in->len + 1, &s->stop);
        if (idle) {
            long long t = atomic_load(&s->conn_idle[c->slot]);
            idle = false;
            if (t < 0 || !atomic_compare_exchange_strong(&s->conn_idle[c->slot], &t, 0)) return false;   // chiusa da take_slot
        }
        if (!got) return false;
        if (!hfirst) hfirst = now_ms();
    }
    if (idle) { long long t = atomic_load(&s->conn_idle[c->slot]); if (t > 0) atomic_compare_exchange_strong(&s->conn_idle[c->slot], &t, 0); }
    size_t head_len = (size_t)(hend - in->data) + 4;
    if (head_len > s->max_header) {               // arrivate tutte insieme, ma oltre il limite: 431 lo stesso
        Response rs = { .close = true };
        json_error(&rs, 431, "request headers too large");
        send_response(s, c->fd, NULL, &rs);
        free(rs.body.data);
        return false;
    }
    double t0 = now_ms();
    Request rq;
    memset(&rq, 0, sizeof(rq));
    char saved = in->data[head_len - 2];
    in->data[head_len - 2] = '\0';              // la testata termina con l'ultimo \r\n
    rq.client = c->client;
    rq.client_port = c->client_port;
    rq.peer_local_port = s->root_pw && !c->tls && !c->https && !c->unix_sock ? sock_local_port(c->fd) : 0;
    rq.fd = c->fd;
    rq.https = c->https;
    rq.https_port = s->https_port;
    {                                            // tutte le intestazioni servono a PHP (HTTP_*) e al proxy
        const char* first = strstr(in->data, "\r\n");
        rq.headers = first ? strdup(first + 2) : NULL;
    }
    int perr = parse_head(s, in->data, &rq);
    in->data[head_len - 2] = saved;
    Response rs = {0};
    snprintf(rs.client, sizeof(rs.client), "%s", c->client);
    if (perr) {
        rs.close = true;
        json_error(&rs, perr, "%s", perr == 413 ? "request body too large" :
                                    perr == 411 ? "a Content-Length header (or a chunked body) is required" :
                                    perr == 501 ? "unsupported Transfer-Encoding (only chunked)" :
                                    perr == 414 ? "request target longer than 8 KB" :
                                    perr == 431 ? "a request header is too long" : "malformed request");
        send_response(s, c->fd, &rq, &rs);
        free(rs.body.data);
        free(rq.headers);
        return false;
    }
    size_t used;                                 // byte della richiesta in in->data (intestazione + corpo)
    JsonBuf chunked = {0};
    Spool spool = {0};
    char after = 0;
    if (rq.chunked) {
        int cerr = read_chunked(s, c, in, head_len, &chunked, &used);
        if (cerr) {
            free(chunked.data);
            if (cerr > 0) {
                rs.close = true;
                json_error(&rs, cerr, "%s", cerr == 413 ? "request body too large" : "malformed chunked body");
                send_response(s, c->fd, &rq, &rs);
                free(rs.body.data);
            }
            free(rq.headers);
            return false;
        }
        jb_raw(&chunked, "", 1);                 // terminatore (il corpo resta di chunked.len - 1 byte)
        if (chunked.oom) { free(chunked.data); free(rq.headers); return false; }
        rq.body = chunked.data;
        rq.body_len = rq.content_length = chunked.len - 1;
        rq.has_length = true;
    } else if (rq.content_length > SPOOL_MIN) {  // corpo grande: su disco mentre arriva, non in memoria
        size_t inbody = in->len - head_len < rq.content_length ? in->len - head_len : rq.content_length;
        if (!spool_body(c->fd, in->data + head_len, inbody, rq.content_length, &s->stop, &spool)) {
            free(rq.headers);
            return false;
        }
        // i byte del corpo già letti escono dal buffer: resta l'intestazione e, dopo, l'eventuale richiesta seguente
        memmove(in->data + head_len, in->data + head_len + inbody, in->len - head_len - inbody);
        in->len -= inbody;
        in->data[in->len] = '\0';
        used = head_len;
        after = in->data[used];
        rq.body = spool.map;
        rq.body_len = rq.content_length;
    } else {
        if (!fill(c->fd, in, head_len + rq.content_length, &s->stop)) { free(rq.headers); return false; }
        used = head_len + rq.content_length;
        after = in->data[used];
        in->data[used] = '\0';
        rq.body = in->data + head_len;
        rq.body_len = rq.content_length;
    }

    resolve_site(s, &rq);
    if (rq.proxy) {                              // sito servito da un dev server: la richiesta passa a lui
        if (!rq.chunked) in->data[used] = after; // il corpo ha la sua lunghezza; i byte dopo vanno inoltrati intatti
        bool keep = proxy_request(s, c, in, &rq, used, t0);
        free(chunked.data);
        spool_free(&spool);
        free(rq.headers);
        if (!keep) return false;
        memmove(in->data, in->data + used, in->len - used);
        in->len -= used;
        in->data[in->len] = '\0';
        return true;
    }
    route(s, &rq, &rs);
    rs.close = rs.close || !rq.keep_alive || s->stop || (rs.streamed && rq.http10);
    if (!rq.chunked) in->data[used] = after;
    free(chunked.data);
    spool_free(&spool);
    rq.body = NULL;
    bool sent = rs.streamed ? true : send_response(s, c->fd, &rq, &rs);
    double ms = now_ms() - t0;
    if (!s->cfg.quiet) {
        char lp[300];
        one_line(lp, sizeof(lp), rq.path);                // il percorso decodificato: niente byte di controllo
        fprintf(stderr, "[segvault-server] %s %s %s -> %d (%llu bytes, %.1f ms)\n",
                c->client, rq.method, lp, rs.status, (unsigned long long)rs.body.len, ms);
    }
    if (strcmp(rq.method, "OPTIONS")) log_request(s, c->client, &rq, &rs, ms);
    free(rs.body.data);
    free(rs.own_headers);
    if (rs.file) fclose(rs.file);
    free(rq.headers);
    if (!sent || rs.close) return false;
    // richieste in coda (pipelining): si sposta il resto all'inizio
    memmove(in->data, in->data + used, in->len - used);
    in->len -= used;
    in->data[in->len] = '\0';
    return true;
}

static void serve_connection(Conn* c) {
    InBuf in = {0};
    set_timeout(c->fd, IDLE_TIMEOUT_MS);
    db_set_lock_wait_hooks(lock_wait_leave, lock_wait_enter, c->s);
    // connessione dal ponte TLS: "SVTLS <segreto> <ip> <porta>\r\n" prima della richiesta
    SvServer* s = c->s;
    if (s->tls && !strncmp(c->client, "127.", 4)) {
        if (!fill(c->fd, &in, 6, &s->stop)) { free(in.data); return; }
        if (!memcmp(in.data, "SVTLS ", 6)) {
            size_t e;
            while ((e = find_crlf(&in, 0)) == (size_t)-1) {
                if (in.len > 300 || !fill(c->fd, &in, in.len + 1, &s->stop)) { free(in.data); return; }
            }
            char sec[80] = "", ip[64] = "";
            int port = 0;
            in.data[e] = '\0';
            if (sscanf(in.data + 6, "%79s %63s %d", sec, ip, &port) != 3 || !secret_equal(sec, s->tls_secret)) { free(in.data); return; }
            c->https = true;
            snprintf(c->client, sizeof(c->client), "%s", ip);
            c->client_port = port;
            memmove(in.data, in.data + e + 2, in.len - e - 2);
            in.len -= e + 2;
            in.data[in.len] = '\0';
        }
    }
    while (serve_one(c->s, c, &in)) {}          // keep-alive: una richiesta dopo l'altra
    free(in.data);
}

// ── thread, accettazione ────────────────────────────────────────

static void conn_finish(Conn* c) {
    SvServer* s = c->s;
    if (c->mytls) tls_close(c->mytls);
    mx_lock(&s->conn_mx);
    if (c->slot >= 0) s->conns[c->slot] = BAD_SOCK;   // -1: connessione interna in memoria (nessuno slot)
    s->active--;
    mx_unlock(&s->conn_mx);
    sock_close(c->fd);
    free(c);
}

// stack dei thread che eseguono SQL: 8 MB riservati (solo memoria virtuale). Il default di Windows (quello
// dell'eseguibile, 1-2 MB) non basta per le viste annidate al limite (16) o per procedure / trigger annidati: con
// 1 MB una catena di viste faceva cadere il server (P3.9). Su Linux il default dipende da ulimit -s
#define SV_THREAD_STACK ((size_t)8 << 20)

#ifdef _WIN32
static DWORD WINAPI conn_thread(LPVOID arg) { Conn* c = (Conn*)arg; if (c->tls) tls_serve(c->s->tls, c->fd, c->client, c->client_port, c->s->port, c->s->tls_secret, &c->s->stop); else if (c->smtp) mail_smtp_serve(c->s->mail, c->fd, c->client, &c->s->stop); else if (c->redis) resp_serve(c->s->redis, c->fd, &c->s->stop); else if (c->mysql) serve_mysql(c); else serve_connection(c); conn_finish(c); return 0; }
static bool spawn(Conn* c) {
    HANDLE h = CreateThread(NULL, SV_THREAD_STACK, conn_thread, c, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) return false;
    CloseHandle(h);
    return true;
}
#else
static void* conn_thread(void* arg) { Conn* c = (Conn*)arg; if (c->tls) tls_serve(c->s->tls, c->fd, c->client, c->client_port, c->s->port, c->s->tls_secret, &c->s->stop); else if (c->smtp) mail_smtp_serve(c->s->mail, c->fd, c->client, &c->s->stop); else if (c->redis) resp_serve(c->s->redis, c->fd, &c->s->stop); else if (c->mysql) serve_mysql(c); else serve_connection(c); conn_finish(c); return NULL; }
static bool spawn(Conn* c) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, SV_THREAD_STACK);
    bool ok = pthread_create(&t, &a, conn_thread, c) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
#endif

// ── connessioni interne in memoria (P2.5) ──
// Il ponte TLS e ogni stream HTTP/2 parlano al server HTTP con un socketpair invece di una connessione TCP
// a 127.0.0.1: niente accept né slot di connessione. Il ponte TLS HTTP/1.1 (una connessione lunga) ha il suo
// thread come prima; gli stream HTTP/2 (una richiesta ciascuno, "Connection: close") vanno in coda a un pool
// fisso di INNER_WORKERS thread, così 50 connessioni HTTP/2 con 32 stream ciascuna non diventano 1600 thread.
// Coda piena: lo stream riceve 503. Windows non ha socketpair: resta la connessione TCP locale.
#ifndef _WIN32
#define INNER_WORKERS 24
#define INNER_QUEUE   8192
typedef struct InnerPool {
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    Conn*           q[INNER_QUEUE];
    int             head, n;
    pthread_t       th[INNER_WORKERS];
    int             nth;
    bool            stop;
} InnerPool;

static void* inner_worker(void* arg) {
    SvServer* s = arg;
    InnerPool* p = s->inner;
    for (;;) {
        pthread_mutex_lock(&p->mx);
        while (!p->n && !p->stop) pthread_cond_wait(&p->cv, &p->mx);
        if (!p->n) { pthread_mutex_unlock(&p->mx); break; }     // stop e coda vuota
        Conn* c = p->q[p->head];
        p->head = (p->head + 1) % INNER_QUEUE;
        p->n--;
        pthread_mutex_unlock(&p->mx);
        serve_connection(c);
        conn_finish(c);
    }
    return NULL;
}

static bool inner_enqueue(SvServer* s, Conn* c) {
    if (!s->inner) {                                   // primo stream: si avvia il pool (con conn_mx)
        mx_lock(&s->conn_mx);
        if (!s->inner) {
            InnerPool* p = calloc(1, sizeof(InnerPool));
            if (p) {
                pthread_mutex_init(&p->mx, NULL);
                pthread_cond_init(&p->cv, NULL);
                s->inner = p;
                pthread_attr_t ta;
                pthread_attr_init(&ta);
                pthread_attr_setstacksize(&ta, SV_THREAD_STACK);
                for (int i = 0; i < INNER_WORKERS; i++)
                    if (pthread_create(&p->th[p->nth], &ta, inner_worker, s) == 0) p->nth++;
                pthread_attr_destroy(&ta);
            }
        }
        mx_unlock(&s->conn_mx);
        if (!s->inner || !s->inner->nth) return false;
    }
    InnerPool* p = s->inner;
    pthread_mutex_lock(&p->mx);
    bool ok = !p->stop && p->n < INNER_QUEUE;
    if (ok) {
        p->q[(p->head + p->n) % INNER_QUEUE] = c;
        p->n++;
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&p->mx);
    return ok;
}

static void inner_pool_stop(SvServer* s) {
    InnerPool* p = s->inner;
    if (!p) return;
    pthread_mutex_lock(&p->mx);
    p->stop = true;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mx);
    for (int i = 0; i < p->nth; i++) pthread_join(p->th[i], NULL);
    pthread_mutex_destroy(&p->mx);
    pthread_cond_destroy(&p->cv);
    free(p);
    s->inner = NULL;
}

static sock_t inner_connect(void* ud, bool one_request) {
    SvServer* s = ud;
    if (s->stop) return BAD_SOCK;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return BAD_SOCK;
    Conn* c = calloc(1, sizeof(Conn));
    if (!c) { close(sv[0]); close(sv[1]); return BAD_SOCK; }
    c->s = s;
    c->fd = sv[1];
    c->slot = -1;
    snprintf(c->client, sizeof(c->client), "127.0.0.1");   // il vero indirizzo arriva con la riga SVTLS
    mx_lock(&s->conn_mx);
    s->active++;
    mx_unlock(&s->conn_mx);
    bool ok = one_request ? inner_enqueue(s, c) : spawn(c);
    if (!ok) {
        mx_lock(&s->conn_mx);
        s->active--;
        mx_unlock(&s->conn_mx);
        close(sv[0]);
        close(sv[1]);
        free(c);
        return BAD_SOCK;
    }
    return sv[0];
}
#endif

// thread del processo (diagnostica: /api/v1/metrics, test del carico HTTP/2); -1 se non si sa
int sv_process_threads(void) {
#ifdef __linux__
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int n = -1;
    while (fgets(line, sizeof(line), f)) if (!strncmp(line, "Threads:", 8)) { n = atoi(line + 8); break; }
    fclose(f);
    return n;
#else
    return -1;
#endif
}

// socket in ascolto su addr:port (port 0 = scelta dal sistema, *actual = quella vera)
static sock_t listen_tcp(const char* addr_s, int port, int* actual) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr(addr_s);
    sock_t fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == BAD_SOCK) return BAD_SOCK;
    int one = 1;
#ifndef _WIN32
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#else
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
#endif
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) { sock_close(fd); return BAD_SOCK; }
    socklen_t al = sizeof(addr);
    getsockname(fd, (struct sockaddr*)&addr, &al);
    *actual = ntohs(addr.sin_port);
    return fd;
}

// ── porte occupate ──────────────────────────────────────────────

// P4.22: la porta di cui parla un errore di avvio ("port 3306 (MySQL) is in use by ...", "cannot listen on
// 127.0.0.1:8484 ..."), 0 se non è un errore di porta
int sv_busy_port(const char* err) {
    if (!err) return 0;
    const char* p = strstr(err, "port ");
    if (p && strstr(err, "is in use")) return atoi(p + 5);
    p = strstr(err, "cannot listen on ");
    if (p && (p = strchr(p + 17, ':'))) return atoi(p + 1);
    return 0;
}

int sv_next_free_port(const char* bind_addr, int from) {
    const char* a = bind_addr && bind_addr[0] ? bind_addr : "127.0.0.1";
    for (int port = from + 1; port <= 65535 && port <= from + 200; port++) {
        int got;
        sock_t fd = listen_tcp(a, port, &got);
        if (fd == BAD_SOCK) continue;
        sock_close(fd);
        return port;
    }
    return 0;
}

bool sv_port_owner(int port, char* out, size_t outsz) {
    out[0] = '\0';
#ifdef _WIN32
    ULONG sz = 0;
    GetExtendedTcpTable(NULL, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    MIB_TCPTABLE_OWNER_PID* t = sz ? malloc(sz) : NULL;
    bool found = false;
    if (t && GetExtendedTcpTable(t, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
        for (DWORD i = 0; i < t->dwNumEntries && !found; i++) {
            if (ntohs((u_short)t->table[i].dwLocalPort) != port) continue;
            DWORD pid = t->table[i].dwOwningPid;
            char name[MAX_PATH] = "";
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) {
                DWORD nl = sizeof(name);
                if (!QueryFullProcessImageNameA(h, 0, name, &nl)) name[0] = '\0';
                CloseHandle(h);
            }
            const char* b = strrchr(name, '\\');
            snprintf(out, outsz, "%s (pid %lu)", name[0] ? (b ? b + 1 : name) : "another program", (unsigned long)pid);
            found = true;
        }
    }
    free(t);
    return found;
#else
    // /proc/net/tcp[6]: la riga in ascolto (stato 0A) sulla porta -> inode del socket -> processo con quel socket
    unsigned long inode = 0;
    unsigned uid = 0;
    static const char* const F[] = { "/proc/net/tcp", "/proc/net/tcp6" };
    for (int k = 0; k < 2 && !inode; k++) {
        FILE* f = fopen(F[k], "r" SV_FE);
        if (!f) continue;
        char line[512];
        if (!fgets(line, sizeof(line), f)) { fclose(f); continue; }
        while (fgets(line, sizeof(line), f)) {
            char local[64], rem[64];
            unsigned st, u;
            unsigned long ino;
            if (sscanf(line, "%*d: %63s %63s %x %*s %*s %*s %u %*d %lu", local, rem, &st, &u, &ino) != 5) continue;
            char* colon = strrchr(local, ':');
            if (st != 0x0A || !colon || (int)strtol(colon + 1, NULL, 16) != port) continue;
            inode = ino;
            uid = u;
            break;
        }
        fclose(f);
    }
    if (!inode) return false;
    char want[64];
    snprintf(want, sizeof(want), "socket:[%lu]", inode);
    DIR* d = opendir("/proc");
    struct dirent* e;
    while (d && (e = readdir(d)) && !out[0]) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char fdp[300];
        snprintf(fdp, sizeof(fdp), "/proc/%s/fd", e->d_name);
        DIR* fd = opendir(fdp);
        struct dirent* x;
        while (fd && (x = readdir(fd))) {
            char lp[600], tgt[128];
            snprintf(lp, sizeof(lp), "%s/%s", fdp, x->d_name);
            ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
            if (n <= 0) continue;
            tgt[n] = '\0';
            if (strcmp(tgt, want)) continue;
            char cp[300], comm[64] = "";
            snprintf(cp, sizeof(cp), "/proc/%s/comm", e->d_name);
            FILE* c = fopen(cp, "r" SV_FE);
            if (c) { if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = '\0'; fclose(c); }
            snprintf(out, outsz, "%s (pid %s)", comm[0] ? comm : "a program", e->d_name);
            break;
        }
        if (fd) closedir(fd);
    }
    if (d) closedir(d);
    // processo di un altro utente (es. il servizio mysqld del sistema): almeno il suo utente
    if (!out[0]) snprintf(out, outsz, "a program of user %u%s", uid, uid == 0 ? " (root: a system service)" : "");
    return true;
#endif
}

static bool port_free(const char* addr_s, int port) {
    int actual;
    sock_t fd = listen_tcp(addr_s, port, &actual);
    if (fd == BAD_SOCK) return false;
    sock_close(fd);
    return true;
}

int sv_ports_check(const SvServerConfig* cfg, char* msg, size_t msgsz) {
    const char* addr = cfg->bind_addr ? cfg->bind_addr : "127.0.0.1";
    struct { bool on; int port; const char* what; const char* hint; } P[] = {
        { true, cfg->port, "web", "another web server (Apache, nginx, XAMPP)?" },
        { cfg->mysql, cfg->mysql_port, "MySQL", "MySQL / MariaDB / XAMPP already running?" },
        { cfg->mail, cfg->mail_port, "mail catcher", "Mailpit / MailHog already running?" },
        { cfg->https, cfg->https_port, "HTTPS", "another web server?" },
    };
    int busy = 0;
    size_t k = 0;
    msg[0] = '\0';
    for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
        if (!P[i].on || P[i].port <= 0 || port_free(addr, P[i].port)) continue;
        char who[160];
        bool known = sv_port_owner(P[i].port, who, sizeof(who));
        if (k < msgsz)
            k += (size_t)snprintf(msg + k, msgsz - k, "%sport %d (%s) is in use%s%s%s", busy ? "; " : "", P[i].port, P[i].what,
                                  known ? " by " : " - ", known ? who : P[i].hint, "");
        busy++;
    }
    return busy;
}

// percorso di questo eseguibile (per sendmail_path di PHP)
static bool __attribute__((unused)) self_exe(char* out, size_t n) {
#ifdef _WIN32
    DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
    return k > 0 && k < n;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    if (k <= 0) return false;
    out[k] = '\0';
    return true;
#endif
}


// ── servizi: avvio e arresto uno per uno ────────────────────────

enum { CK_HTTP = 0, CK_MYSQL = 1, CK_SMTP = 2, CK_TLS = 3, CK_REDIS = 4 };
#define MAX_REDIS_CONNS 64           // P4.11: client Redis insieme (worker, sessioni, cache)

// uno slot libero di conns[] per una connessione di quel tipo, entro il suo budget (P2.16: HTTP + HTTPS max_clients,
// MySQL max_mysql, SMTP max_smtp) e il limite per indirizzo; -1 = nessuno. Con il budget HTTP pieno si chiude la
// connessione keep-alive inattiva da più tempo (come fanno nginx e Apache: il browser la riapre da solo) e si
// aspetta che il suo thread liberi il posto. Lo chiama solo il ciclo di accept: uno slot trovato libero resta libero
static int take_slot(SvServer* s, int kind, uint64_t akey) {
    bool web = kind == CK_HTTP || kind == CK_TLS;
    int budget = kind == CK_MYSQL ? s->cfg.max_mysql : kind == CK_SMTP ? s->cfg.max_smtp : kind == CK_REDIS ? MAX_REDIS_CONNS : s->cfg.max_clients;
    int per_addr = s->cfg.max_per_addr > 0 ? s->cfg.max_per_addr : MAX_PER_ADDR;
    for (int round = 0; round < 2; round++) {
        mx_lock(&s->conn_mx);
        int slot = -1, same = 0, used = 0, victim = -1;
        long long oldest = 0;
        for (int i = 0; i < s->nslots; i++) {
            if (s->conns[i] == BAD_SOCK) { if (slot < 0) slot = i; continue; }
            if (akey && s->conn_addr && s->conn_addr[i] == akey) same++;
            int k = s->conn_kind[i];
            if (k == kind || (web && (k == CK_HTTP || k == CK_TLS))) used++;
            long long t = atomic_load(&s->conn_idle[i]);
            if (k == CK_HTTP && t > 0 && (victim < 0 || t < oldest)) { victim = i; oldest = t; }
        }
        if (akey && same >= per_addr) { mx_unlock(&s->conn_mx); return -1; }
        if (used < budget && slot >= 0) { mx_unlock(&s->conn_mx); return slot; }
        if (round == 1 || !web || victim < 0) { mx_unlock(&s->conn_mx); return -1; }
        // -1 = scelta: se intanto è arrivata una richiesta (il thread ha già rimesso 0) non la si tocca
        if (!atomic_compare_exchange_strong(&s->conn_idle[victim], &oldest, -1)) { mx_unlock(&s->conn_mx); continue; }
        shutdown(s->conns[victim], 2);              // il thread della connessione esce e libera lo slot
        mx_unlock(&s->conn_mx);
        for (double t0 = now_ms(); now_ms() - t0 < 500;) {
            mx_lock(&s->conn_mx);
            bool freed = s->conns[victim] == BAD_SOCK;
            mx_unlock(&s->conn_mx);
            if (freed) break;
            sleep_ms(1);
        }
    }
    return -1;
}

static void svc_port_error(SvServer* s, int port, const char* what, char* err, size_t errsz) {
    char who[160];
    if (sv_port_owner(port, who, sizeof(who))) snprintf(err, errsz, "port %d (%s) is in use by %s", port, what, who);
    else snprintf(err, errsz, "cannot listen on %s:%d for %s (port in use?)", s->cfg.bind_addr, port, what);
}

// socket in ascolto pubblicato per il ciclo di accept
static void svc_publish(SvServer* s, sock_t* slot, sock_t fd) {
    mx_lock(&s->svc_mx);
    *slot = fd;
    mx_unlock(&s->svc_mx);
}

// servizio fermato: niente nuove connessioni (il socket lo chiude il ciclo di accept), quelle aperte si chiudono
static void svc_unpublish(SvServer* s, sock_t* slot, int kind) {
    mx_lock(&s->svc_mx);
    if (*slot != BAD_SOCK) {
        if (s->n_to_close < 8) s->to_close[s->n_to_close++] = *slot;
        else sock_close(*slot);
        *slot = BAD_SOCK;
    }
    mx_unlock(&s->svc_mx);
    mx_lock(&s->conn_mx);
    for (int i = 0; s->conns && i < s->nslots; i++)
        if (s->conns[i] != BAD_SOCK && s->conn_kind[i] == kind) shutdown(s->conns[i], 2);
    mx_unlock(&s->conn_mx);
}


// un messaggio catturato: una riga nel registro
static void mail_logged(void* ud, const char* client, const char* from, const char* to, const char* subject, long id) {
    char det[200];
    snprintf(det, sizeof(det), "#%ld %s (from %s)", id, subject[0] ? subject : "(no subject)", from);
    log_entry((SvServer*)ud, client, "mail", "MAIL", to, det, "", 200, 0, 0);
}

// P4.11: Redis compatibile, solo su 127.0.0.1 (vedi server.h); i dati restano finché il server gira (anche spento e
// riacceso), come una cache
static bool svc_redis_start(SvServer* s, char* err, size_t errsz) {
    if (!s->redis && !(s->redis = resp_store_new((long long)s->cfg.redis_max_mb << 20))) { snprintf(err, errsz, "redis: out of memory"); return false; }
    int port;
    sock_t fd = listen_tcp("127.0.0.1", s->cfg.redis_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.redis_port, "Redis", err, errsz); return false; }
    s->redis_port = port;
    svc_publish(s, &s->redis_fd, fd);
    return true;
}

static bool svc_mail_start(SvServer* s, char* err, size_t errsz) {
    if (!s->mail) {
        char merr[300];
        s->mail = mail_store_open(s->mail_dir ? s->mail_dir : "mail", merr, sizeof(merr));
        if (!s->mail) { snprintf(err, errsz, "mail: %s", merr); return false; }
        mail_set_notify(s->mail, mail_logged, s);
        mail_set_limits(s->mail, 0, (long long)s->cfg.mail_max_mb << 20);
        if (!mail_set_relay(s->mail, s->mail_relay, s->mail_relay_ca, merr, sizeof(merr))) {
            mail_store_free(s->mail);
            s->mail = NULL;
            snprintf(err, errsz, "%s", merr);
            return false;
        }
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.mail_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.mail_port, "mail catcher", err, errsz); return false; }
    s->mail_port = port;
    svc_publish(s, &s->mail_fd, fd);
    return true;
}

static bool svc_https_start(SvServer* s, char* err, size_t errsz) {
    if (!s->tls) {
        char terr[300];
        s->tls = tls_create(s->cert_dir ? s->cert_dir : "certs", terr, sizeof(terr));
        if (!s->tls) { snprintf(err, errsz, "HTTPS: %s", terr); return false; }
        if (!sv_random_token(s->tls_secret, 24)) { snprintf(err, errsz, "HTTPS: no random source"); return false; }
        snprintf(s->tls_info, sizeof(s->tls_info), "%s, CA %s", tls_library(s->tls), tls_ca_path(s->tls));
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.https_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.https_port, "HTTPS", err, errsz); return false; }
    s->https_port = port;
    h2_set_enabled(s->cfg.http2);
    svc_publish(s, &s->https_fd, fd);
    return true;
}

static bool svc_mysql_start(SvServer* s, char* err, size_t errsz) {
    // TLS per il protocollo MySQL con la CA locale, se OpenSSL c'è (senza: connessioni in chiaro, come prima)
    if (!s->tls && s->cert_dir) {
        char terr[300];
        s->tls = tls_create(s->cert_dir, terr, sizeof(terr));
        if (s->tls && sv_random_token(s->tls_secret, 24))
            snprintf(s->tls_info, sizeof(s->tls_info), "%s, CA %s", tls_library(s->tls), tls_ca_path(s->tls));
    }
    int port;
    sock_t fd = listen_tcp(s->cfg.bind_addr, s->cfg.mysql_port, &port);
    if (fd == BAD_SOCK) { svc_port_error(s, s->cfg.mysql_port, "MySQL", err, errsz); return false; }
    s->mysql_port = port;
    mw_set_config(s->tls != NULL, s->cfg.max_mysql);
    svc_publish(s, &s->mysql_fd, fd);
#ifndef _WIN32
    if (s->cfg.mysql_socket && s->cfg.mysql_socket[0] && s->mysql_unix_fd == BAD_SOCK) {   // socket Unix (solo il proprietario)
        struct sockaddr_un ua;
        memset(&ua, 0, sizeof(ua));
        ua.sun_family = AF_UNIX;
        if (strlen(s->cfg.mysql_socket) < sizeof(ua.sun_path)) {
            snprintf(ua.sun_path, sizeof(ua.sun_path), "%s", s->cfg.mysql_socket);
            unlink(ua.sun_path);
            sock_t uf = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (uf != BAD_SOCK && bind(uf, (struct sockaddr*)&ua, sizeof(ua)) == 0 && chmod(ua.sun_path, 0600) == 0 && listen(uf, 64) == 0)
                svc_publish(s, &s->mysql_unix_fd, uf);
            else if (uf != BAD_SOCK) sock_close(uf);
        }
    }
#endif
    return true;
}

// impostazioni -d per i processi di quel php-cgi (cgi NULL = backend esterno: solo quelle che non dipendono dal binario)
static int php_ini_build(SvServer* s, const char* cgi, const char** ini, char (*ini_buf)[1400]) {
    int n_ini = 0;
    // PHP senza php.ini (lo zip di PHP per Windows): estensioni presenti e valori da sviluppo
    if (cgi) {
        int k = fcgi_zero_config(cgi, ini_buf + 2, 30);
        for (int i = 0; i < k; i++) ini[n_ini++] = ini_buf[2 + i];
        // un solo limite per gli upload (P2.4): quello del server (--max-body) vale anche per PHP, così un file
        // che il server accetta non viene scartato da post_max_size (e viceversa)
        unsigned mb = (unsigned)((s->cfg.max_body + (1u << 20) - 1) >> 20);
        snprintf(ini_buf[32], 1400, "post_max_size=%uM", mb);
        snprintf(ini_buf[33], 1400, "upload_max_filesize=%uM", mb);
        ini[n_ini++] = ini_buf[32];
        ini[n_ini++] = ini_buf[33];
    }
    if (s->mail_fd != BAD_SOCK) {                     // mail() di PHP verso la cattura delle email
#ifdef _WIN32
        snprintf(ini_buf[0], 1400, "SMTP=127.0.0.1");
        snprintf(ini_buf[1], 1400, "smtp_port=%d", s->mail_port);
        ini[n_ini++] = ini_buf[0];
        ini[n_ini++] = ini_buf[1];
#else
        char exe[1024];
        if (s->self_exe_path) snprintf(exe, sizeof(exe), "%s", s->self_exe_path);
        else if (!self_exe(exe, sizeof(exe))) exe[0] = '\0';
        if (exe[0] && !strchr(exe, '\'')) {
            snprintf(ini_buf[0], 1400, "sendmail_path='%s' --sendmail %d", exe, s->mail_port);
            ini[n_ini++] = ini_buf[0];
        }
#endif
    }
#ifndef _WIN32
    if (s->cfg.mysql_socket && s->cfg.mysql_socket[0] && n_ini + 2 <= 36) {   // mysqli('localhost') / PDO senza host
        snprintf(ini_buf[34], 1400, "mysqli.default_socket=%s", s->cfg.mysql_socket);
        snprintf(ini_buf[35], 1400, "pdo_mysql.default_socket=%s", s->cfg.mysql_socket);
        ini[n_ini++] = ini_buf[34];
        ini[n_ini++] = ini_buf[35];
    }
#endif
    return n_ini;
}

static bool svc_php_start(SvServer* s, char* err, size_t errsz) {
    if (!s->php_cgi_path && !s->php_fcgi_addr) { snprintf(err, errsz, "PHP: no php-cgi configured"); return false; }
    bool any_dir = s->static_dir != NULL;
    for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) any_dir = true;
    if (!any_dir) { snprintf(err, errsz, "PHP needs a web folder (--static DIR or --site NAME=DIR)"); return false; }
    char (*ini_buf)[1400] = calloc(36, 1400);            // (non per thread: P2.16; il pool copia le stringhe)
    if (!ini_buf) { snprintf(err, errsz, "out of memory"); return false; }
    const char* ini[36];
    int n_ini = php_ini_build(s, s->php_cgi_path, ini, ini_buf);
    char perr[300];
    FcgiPool* pool = s->php_fcgi_addr ? fcgi_pool_external(s->php_fcgi_addr, perr, sizeof(perr))
                                      : fcgi_pool_spawn(s->php_cgi_path, s->cfg.php_workers, ini, n_ini, perr, sizeof(perr));
    free(ini_buf);
    if (!pool) { snprintf(err, errsz, "PHP: %s", perr); return false; }
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++)
        if (!s->php_refs[i].pool) { s->php_refs[i].pool = pool; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
    s->php = pool;
    mx_unlock(&s->svc_mx);
    return true;
}

// P4.7: versione di PHP chiesta per la richiesta: quella del sito (--site-php), poi il file .php-version (o una riga
// "php X" di .tool-versions, come asdf) nella cartella del sito o, se è public/, in quella sopra. "" = predefinita
static bool php_version_file(const char* path, bool tool, char* out, size_t n) {
    FILE* f = fopen(path, "r" SV_FE);
    if (!f) return false;
    char line[256];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (tool) {
            if (strncmp(p, "php", 3) || (p[3] != ' ' && p[3] != '\t')) continue;
            p += 3;
            while (*p == ' ' || *p == '\t') p++;
        } else if (!strncasecmp(p, "php", 3)) { p += 3; if (*p == '-' || *p == '@') p++; }
        size_t k = 0;
        while (k + 1 < n && (isdigit((unsigned char)p[k]) || p[k] == '.')) { out[k] = p[k]; k++; }
        out[k] = '\0';
        found = k > 0 && fcgi_version_match(out, out);
        if (!tool) break;                                 // .php-version: solo la prima riga
    }
    fclose(f);
    if (!found) out[0] = '\0';
    return found;
}
// versione per il sito name (con nome: --site-php; NULL = cartella automatica) con radice root
void php_site_version(SvServer* s, const char* name, const char* root, char* out, size_t n) {
    out[0] = '\0';
    if (name && name[0]) {
        const Site* st = find_site(s, name, strlen(name));
        if (st && st->php[0]) { snprintf(out, n, "%s", st->php); return; }
    }
    if (!root) return;
    char p[4200];
    snprintf(p, sizeof(p), "%.4000s/.php-version", root);
    if (php_version_file(p, false, out, n)) return;
    snprintf(p, sizeof(p), "%.4000s/.tool-versions", root);
    if (php_version_file(p, true, out, n)) return;
    size_t rl = strlen(root);
    if (rl > 7 && !strcmp(root + rl - 7, "/public")) {      // Laravel / Symfony: il progetto è la cartella sopra
        snprintf(p, sizeof(p), "%.*s/.php-version", (int)(rl - 7), root);
        if (php_version_file(p, false, out, n)) return;
        snprintf(p, sizeof(p), "%.*s/.tool-versions", (int)(rl - 7), root);
        php_version_file(p, true, out, n);
    }
}
// P4.24: segvault.json del progetto (nella cartella del sito o, se è public/, in quella sopra): versione di PHP e
// impostazioni -d in più ("extension=redis\nmemory_limit=1G", ordinate: la chiave del pool). false se non c'è
//   { "php": "8.3", "extensions": ["redis", "intl"], "ini": { "memory_limit": "1G", "display_errors": false } }
// Nomi di estensioni e chiavi solo [A-Za-z0-9_.], valori senza a capo (vanno a php-cgi come argomenti, senza shell):
// il resto si salta. Niente di più di quello che il codice del sito può già fare
static bool ini_name_ok(const char* s, size_t n) {
    if (!n || n > 64) return false;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '.') return false;
    return true;
}
static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
// segvault.json del progetto di root (nella cartella o sopra public/): l'oggetto JSON (json_free) e dove sta; NULL se
// non c'è o non è JSON valido (detto nel log)
static JsonVal* manifest_load(const char* root, char* where, size_t wn) {
    where[0] = '\0';
    if (!root) return NULL;
    char p[4200];
    FILE* f = NULL;
    size_t rl = strlen(root);
    snprintf(p, sizeof(p), "%.4000s/segvault.json", root);
    if (!(f = fopen(p, "rb" SV_FE)) && rl > 7 && !strcmp(root + rl - 7, "/public")) {
        snprintf(p, sizeof(p), "%.*s/segvault.json", (int)(rl - 7), root);
        f = fopen(p, "rb" SV_FE);
    }
    if (!f) return NULL;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char err[200];
    JsonVal* j = json_parse(buf, n, err, sizeof(err));
    if (!j || j->type != JSON_OBJECT) { json_free(j); fprintf(stderr, "[segvault.json] %s is not valid JSON: ignored (%s)\n", p, j ? "not an object" : err); return NULL; }
    snprintf(where, wn, "%s", p);
    return j;
}
bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn) {
    ver[0] = extra[0] = '\0';
    JsonVal* j = manifest_load(root, where, wn);
    if (!j) return false;
    const JsonVal* v = json_get(j, "php");
    if (v && v->type == JSON_STRING && fcgi_version_match(v->str, v->str)) snprintf(ver, vn, "%.20s", v->str);
    else if (v && v->type == JSON_NUMBER && v->num_text) snprintf(ver, vn, "%.20s", v->num_text);   // "php": 8.3
    char* lines[80];
    int nl = 0;
    const JsonVal* ex = json_get(j, "extensions");
    for (int i = 0; ex && ex->type == JSON_ARRAY && i < ex->count && nl < 40; i++) {
        const JsonVal* e = &ex->items[i];
        if (e->type != JSON_STRING || !ini_name_ok(e->str, e->len)) continue;
        bool zend = !strcmp(e->str, "opcache") || !strcmp(e->str, "xdebug");   // estensioni Zend
        size_t l = e->len + 20;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", zend ? "zend_extension" : "extension", e->str); nl++; }
    }
    const JsonVal* ini = json_get(j, "ini");
    for (int i = 0; ini && ini->type == JSON_OBJECT && i < ini->count && nl < 80; i++) {
        const char* k = ini->keys[i];
        const JsonVal* x = &ini->items[i];
        char val[520];
        if (x->type == JSON_STRING && x->len < 500 && !memchr(x->str, '\n', x->len) && !memchr(x->str, '\r', x->len) && strlen(x->str) == x->len)
            snprintf(val, sizeof(val), "%s", x->str);
        else if (x->type == JSON_NUMBER && x->num_text) snprintf(val, sizeof(val), "%.500s", x->num_text);
        else if (x->type == JSON_BOOL) snprintf(val, sizeof(val), "%s", x->boolean ? "On" : "Off");
        else continue;
        if (!ini_name_ok(k, strlen(k))) continue;
        size_t l = strlen(k) + strlen(val) + 2;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", k, val); nl++; }
    }
    json_free(j);
    qsort(lines, (size_t)nl, sizeof(char*), cmp_str);
    size_t at = 0;
    for (int i = 0; i < nl; i++) {
        size_t l = strlen(lines[i]);
        if (at + l + 2 < en) { memcpy(extra + at, lines[i], l); at += l; extra[at++] = '\n'; }
        free(lines[i]);
    }
    if (at) at--;                                          // (senza l'ultimo a capo)
    extra[at] = '\0';
    return true;
}

void php_wanted(SvServer* s, const Request* rq, char* out, size_t n) {
    php_site_version(s, rq->site[0] ? rq->site : NULL, rq->root, out, n);
}
// la versione ver ha chi la esegue: la predefinita (se se ne conosce la versione) o una delle altre
bool php_installed(SvServer* s, const char* ver) {
    if (!ver || !ver[0]) return false;
    mx_lock(&s->svc_mx);
    bool ok = s->php_ver[0] && fcgi_version_match(ver, s->php_ver);
    for (int i = 0; i < s->npv && !ok; i++) ok = fcgi_version_match(ver, s->pv[i].ver);
    mx_unlock(&s->svc_mx);
    return ok;
}

static FcgiPool* php_acquire_pool(SvServer* s, FcgiPool* p) {   // con svc_mx
    for (int i = 0; p && i < PHP_REFS; i++) if (s->php_refs[i].pool == p) s->php_refs[i].refs++;
    return p;
}
// pool per la versione want ("" = predefinita), avviato qui se è la prima richiesta che la vuole. NULL: PHP spento o
// la versione non parte (err). used: la versione che risponde ("" = predefinita, versione non nota)
FcgiPool* php_acquire(SvServer* s, const char* want, char* used, size_t un, char* err, size_t errsz) {
    used[0] = '\0';
    mx_lock(&s->svc_mx);
    FcgiPool* def = s->php;
    int k = -1;
    if (def && want[0] && !s->php_fcgi_addr && !(s->php_ver[0] && fcgi_version_match(want, s->php_ver)))
        for (int i = 0; i < s->npv && k < 0; i++) if (fcgi_version_match(want, s->pv[i].ver)) k = i;
    if (!def || k < 0) {
        bool warn = false;
        if (def && want[0] && !(s->php_ver[0] && fcgi_version_match(want, s->php_ver))) {   // chiesta e non installata
            int w = 0;
            while (w < PHP_VERS && s->pv_warned[w][0] && strcmp(s->pv_warned[w], want)) w++;
            if (w < PHP_VERS && !s->pv_warned[w][0]) { snprintf(s->pv_warned[w], sizeof(s->pv_warned[w]), "%s", want); warn = true; }
        }
        if (def) snprintf(used, un, "%s", s->php_ver);
        FcgiPool* p = php_acquire_pool(s, def);
        mx_unlock(&s->svc_mx);
        if (warn) fprintf(stderr, "[php] PHP %s is asked for (site setting or .php-version) but not installed: using %s%s\n",
                          want, s->php_ver[0] ? "PHP " : "the default PHP", s->php_ver);
        if (!def) snprintf(err, errsz, "PHP was turned off");
        return p;
    }
    snprintf(used, un, "%s", s->pv[k].ver);
    FcgiPool* p = php_acquire_pool(s, s->pv[k].pool);
    bool failed = s->pv[k].failed;
    if (failed) snprintf(err, errsz, "%s", s->pv[k].err);
    mx_unlock(&s->svc_mx);
    if (p || failed) return p;
    // primo uso di questa versione: i suoi processi, con le stesse impostazioni della predefinita
    mx_lock(&s->pv_mx);
    mx_lock(&s->svc_mx);
    p = php_acquire_pool(s, s->pv[k].pool);
    failed = s->pv[k].failed;
    char* path = s->pv[k].path;
    mx_unlock(&s->svc_mx);
    if (!p && !failed) {
        char (*buf)[1400] = malloc(36 * 1400);
        const char* ini[36];
        char perr[300] = "out of memory";
        FcgiPool* np = buf ? fcgi_pool_spawn(path, s->cfg.php_workers, ini, php_ini_build(s, path, ini, buf), perr, sizeof(perr)) : NULL;
        free(buf);
        mx_lock(&s->svc_mx);
        if (np && s->php == def) {                        // (PHP non è stato fermato nel frattempo)
            for (int i = 0; i < PHP_REFS; i++)
                if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
            s->pv[k].pool = np;
            p = php_acquire_pool(s, np);
            np = NULL;
        } else if (!np) {
            s->pv[k].failed = true;
            // prima in un buffer locale: GCC 13 (ubuntu-24.04, la build della release) non sa escludere che ver, nella
            // stessa struttura della destinazione, si sovrapponga (-Wrestrict)
            char msg[sizeof(s->pv[k].err)];
            snprintf(msg, sizeof(msg), "PHP %s: %.180s", s->pv[k].ver, perr);
            memcpy(s->pv[k].err, msg, sizeof(msg));
            snprintf(err, errsz, "%s", msg);
        } else snprintf(err, errsz, "PHP was turned off");
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s (%s)\n", s->pv[k].ver, path);
    }
    mx_unlock(&s->pv_mx);
    return p;
}

void php_release(SvServer* s, FcgiPool* p) {
    FcgiPool* dead = NULL;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++)
        if (s->php_refs[i].pool == p) {
            s->php_refs[i].refs--;
            if (s->php_refs[i].retired && s->php_refs[i].refs <= 0) { dead = p; s->php_refs[i].pool = NULL; }
        }
    mx_unlock(&s->svc_mx);
    fcgi_pool_free(dead);                              // i processi php-cgi del pool fermato
}

// P4.8: la richiesta chiede il debugger? Come Xdebug con start_with_request=trigger: il cookie XDEBUG_SESSION o
// XDEBUG_TRIGGER (quello delle estensioni del browser e di PhpStorm) o lo stesso nome nella query string
// (anche XDEBUG_SESSION_START). Un campo di un POST non conta: il corpo non si legge prima di scegliere il pool
static bool xd_name(const char* n, size_t l) {
    return (l == 14 && !memcmp(n, "XDEBUG_SESSION", 14)) || (l == 14 && !memcmp(n, "XDEBUG_TRIGGER", 14)) ||
           (l == 20 && !memcmp(n, "XDEBUG_SESSION_START", 20));
}
bool php_xdebug_trigger(const Request* rq) {
    for (const char* q = rq->query; *q; ) {
        size_t l = strcspn(q, "&");
        if (xd_name(q, strcspn(q, "=&"))) return true;
        q += l;
        if (*q) q++;
    }
    for (const char* line = rq->headers; line && *line; ) {
        const char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        if (l > 7 && !strncasecmp(line, "Cookie:", 7)) {
            for (const char* c = line + 7; c < line + l; ) {
                while (c < line + l && (*c == ' ' || *c == '\t' || *c == ';')) c++;
                size_t k = 0;
                while (c + k < line + l && c[k] != '=' && c[k] != ';') k++;
                if (k != 20 && xd_name(c, k)) return true;      // (XDEBUG_SESSION_START è solo un parametro)
                while (c < line + l && *c != ';') c++;
            }
        }
        line += l;
        if (*line == '\r') line += 2;
    }
    return false;
}

// il gemello con Xdebug del pool base (preso con php_acquire), avviato qui se è la prima richiesta che lo vuole.
// Torna quello da usare: il gemello (e base viene lasciato) o base stesso se Xdebug non c'è per quella versione
FcgiPool* php_xd_swap(SvServer* s, FcgiPool* base, const char* ver) {
    if (s->php_fcgi_addr) return base;                    // backend esterno: le sue estensioni non sono nostre
    mx_lock(&s->svc_mx);
    PhpXd* x = NULL;
    const char* path = NULL;
    if (base == s->php) { x = &s->php_xd; path = s->php_cgi_path; }
    for (int k = 0; !x && k < s->npv; k++) if (base == s->pv[k].pool) { x = &s->pv[k].xd; path = s->pv[k].path; }
    FcgiPool* p = x ? php_acquire_pool(s, x->pool) : NULL;
    int state = x ? x->state : -1;
    mx_unlock(&s->svc_mx);
    if (p) { php_release(s, base); return p; }
    if (state < 0 || !path) return base;
    mx_lock(&s->pv_mx);                                   // un avvio alla volta (come le versioni, P4.7)
    mx_lock(&s->svc_mx);
    p = php_acquire_pool(s, x->pool);
    state = x->state;
    FcgiPool* def = s->php;
    mx_unlock(&s->svc_mx);
    if (!p && state == 0) {
        char (*buf)[1400] = malloc(40 * 1400);
        const char* ini[40];
        char perr[300] = "out of memory", zend[1400] = "";
        FcgiPool* np = NULL;
        bool have = false;
        if (buf) {
            int n = php_ini_build(s, path, ini, buf);
            have = fcgi_xdebug_find(path, ini, n, zend, sizeof(zend));
            if (have) {
                if (zend[0]) { snprintf(buf[36], 1400, "%s", zend); ini[n++] = buf[36]; }
                ini[n++] = "xdebug.mode=debug,develop";
                ini[n++] = "xdebug.start_with_request=trigger";
                np = fcgi_pool_spawn(path, s->cfg.php_workers, ini, n, perr, sizeof(perr));
            }
        }
        free(buf);
        mx_lock(&s->svc_mx);
        if (np && s->php == def && def) {                 // (PHP non è stato fermato nel frattempo)
            for (int i = 0; i < PHP_REFS; i++)
                if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
            x->pool = np;
            x->state = 1;
            p = php_acquire_pool(s, np);
            np = NULL;
        } else if (s->php == def && def) x->state = -1;
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        const char* v = ver && ver[0] ? ver : "";
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s%swith Xdebug for the requests that ask for it (%s)\n", v, v[0] ? " " : "", path);
        else if (!p && !have) fprintf(stderr, "[php] a request asks for Xdebug (XDEBUG_SESSION / XDEBUG_TRIGGER) but it is not installed for "
                                      "PHP %s%s(%s): served without the debugger\n", v, v[0] ? " " : "", path);
        else if (!p) fprintf(stderr, "[php] PHP %s%swith Xdebug does not start: %s\n", v, v[0] ? " " : "", perr);
    }
    mx_unlock(&s->pv_mx);
    if (!p) return base;
    php_release(s, base);
    return p;
}

// P4.24: il pool della versione di base con le impostazioni extra (righe "k=v" separate da a capo), avviato qui alla
// prima richiesta che le vuole. Torna quello da usare (base viene lasciato) o base stesso se non si può
FcgiPool* php_cfg_swap(SvServer* s, FcgiPool* base, const char* extra, const char* ver, const char* where) {
    if (s->php_fcgi_addr) return base;                    // backend esterno: le sue impostazioni sono sue
    mx_lock(&s->svc_mx);
    const char* path = base == s->php ? s->php_cgi_path : NULL;
    for (int k = 0; !path && k < s->npv; k++) if (base == s->pv[k].pool) path = s->pv[k].path;
    char key[2200];
    snprintf(key, sizeof(key), "%.1000s\x1f%s", path ? path : "", extra);
    int slot = -1, free_slot = -1;
    for (int i = 0; i < PHP_CFG; i++) {
        if (s->pcfg[i].key && !strcmp(s->pcfg[i].key, key)) slot = i;
        else if (!s->pcfg[i].key && free_slot < 0) free_slot = i;
    }
    FcgiPool* p = slot >= 0 ? php_acquire_pool(s, s->pcfg[slot].pool) : NULL;
    bool failed = slot >= 0 && s->pcfg[slot].failed;
    if (p) s->pcfg[slot].last = now_ms();
    bool warn_full = slot < 0 && free_slot < 0 && !s->pcfg_full_warned;
    if (warn_full) s->pcfg_full_warned = true;
    mx_unlock(&s->svc_mx);
    if (p) { php_release(s, base); return p; }
    if (failed || !path) return base;
    if (warn_full) { fprintf(stderr, "[php] more than %d different segvault.json settings at once: %s runs with the plain PHP\n", PHP_CFG, where); return base; }
    if (slot < 0 && free_slot < 0) return base;
    mx_lock(&s->pv_mx);                                   // un avvio alla volta (come le versioni e Xdebug)
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_CFG && slot < 0; i++) if (s->pcfg[i].key && !strcmp(s->pcfg[i].key, key)) slot = i;
    p = slot >= 0 ? php_acquire_pool(s, s->pcfg[slot].pool) : NULL;
    failed = slot >= 0 && s->pcfg[slot].failed;
    FcgiPool* def = s->php;
    mx_unlock(&s->svc_mx);
    if (!p && !failed) {
        char (*buf)[1400] = malloc(36 * 1400);
        const char* ini[36 + 80];
        char* ex = strdup(extra);
        char perr[300] = "out of memory";
        FcgiPool* np = NULL;
        if (buf && ex) {
            int n = php_ini_build(s, path, ini, buf);
            for (char* l = strtok(ex, "\n"); l && n < 36 + 80; l = strtok(NULL, "\n")) ini[n++] = l;   // (dopo: vincono le loro)
            np = fcgi_pool_spawn(path, s->cfg.php_workers, ini, n, perr, sizeof(perr));
        }
        free(buf);
        free(ex);
        mx_lock(&s->svc_mx);
        if (s->php == def && def) {                       // (PHP non è stato fermato nel frattempo)
            if (slot < 0) for (int i = 0; i < PHP_CFG && slot < 0; i++) if (!s->pcfg[i].key) slot = i;
            if (slot >= 0) {
                if (!s->pcfg[slot].key) s->pcfg[slot].key = strdup(key);
                if (np) {
                    for (int i = 0; i < PHP_REFS; i++)
                        if (!s->php_refs[i].pool) { s->php_refs[i].pool = np; s->php_refs[i].refs = 0; s->php_refs[i].retired = false; break; }
                    s->pcfg[slot].pool = np;
                    s->pcfg[slot].last = now_ms();
                    p = php_acquire_pool(s, np);
                    np = NULL;
                } else s->pcfg[slot].failed = true;
            }
        }
        mx_unlock(&s->svc_mx);
        fcgi_pool_free(np);
        if (p && !s->cfg.quiet) fprintf(stderr, "[php] started PHP %s with the settings of %s\n", ver && ver[0] ? ver : "", where);
        else if (!p) fprintf(stderr, "[php] PHP with the settings of %s does not start: %s (served by the plain PHP)\n", where, perr);
    }
    mx_unlock(&s->pv_mx);
    if (!p) return base;
    php_release(s, base);
    return p;
}

// P4.10: una riga di un processo dei siti nel registro (servizio "proc") e, senza --quiet, sullo stderr
static void proc_logged(void* ud, const char* name, const char* line, bool event) {
    SvServer* s = ud;
    // P4.12: cloudflared scrive l'indirizzo del tunnel quick in un riquadro: "|  https://a-b-c.trycloudflare.com  |"
    const char* u = !event && !strcmp(name, "share") ? strstr(line, "https://") : NULL;
    if (u && strstr(u, ".trycloudflare.com")) {
        size_t ul = strcspn(u, " |\t");
        mx_lock(&s->svc_mx);
        bool fresh = strncmp(s->share_url, u, ul) || s->share_url[ul];
        if (fresh) snprintf(s->share_url, sizeof(s->share_url), "%.*s", (int)(ul < 190 ? ul : 190), u);
        mx_unlock(&s->svc_mx);
        if (fresh) fprintf(stderr, "[share] %s is public at %.*s (only the site: the API and the admin pages answer 403)\n",
                           s->share_host, (int)(ul < 190 ? ul : 190), u);
    }
    if (!s->cfg.quiet || event) fprintf(stderr, "[%s] %s\n", name, line);
    log_entry(s, "", "proc", name, line, event ? "process" : "", "", event ? 200 : 0, 0, 0);
}

// P4.10: i "procs" del segvault.json del progetto di root, alla prima richiesta al sito (con --allow-procs)
//   "procs": [ { "name": "vite", "command": "npm run dev", "port": 5173 }, "php artisan queue:work" ]
void proj_procs(SvServer* s, const char* root) {
    if (!root || !s->psup) return;
    mx_lock(&s->svc_mx);
    bool seen = false;
    for (int i = 0; i < s->n_proc_roots && !seen; i++) seen = !strcmp(s->proc_roots[i], root);
    if (!seen && s->n_proc_roots < 64) s->proc_roots[s->n_proc_roots++] = strdup(root);
    mx_unlock(&s->svc_mx);
    if (seen) return;
    char where[4200];
    JsonVal* j = manifest_load(root, where, sizeof(where));
    const JsonVal* ps = j ? json_get(j, "procs") : NULL;
    if (ps && ps->type == JSON_ARRAY && ps->count > 0 && !s->cfg.allow_procs)
        fprintf(stderr, "[procs] %s lists %d process(es): start the server with --allow-procs to run them\n", where, ps->count);
    for (int i = 0; ps && ps->type == JSON_ARRAY && s->cfg.allow_procs && i < ps->count && i < 16; i++) {
        const JsonVal* e = &ps->items[i];
        const char* cmd = e->type == JSON_STRING ? e->str : NULL;
        const char* nm = NULL;
        int port = 0;
        if (e->type == JSON_OBJECT) {
            const JsonVal* c = json_get(e, "command"), *n = json_get(e, "name"), *pt = json_get(e, "port");
            cmd = c && c->type == JSON_STRING ? c->str : NULL;
            nm = n && n->type == JSON_STRING ? n->str : NULL;
            port = pt && pt->type == JSON_NUMBER && pt->number > 0 && pt->number < 65536 ? (int)pt->number : 0;
        }
        if (!cmd || !cmd[0] || strchr(cmd, '\n')) continue;
        char key[4400], cwd[4200];
        snprintf(cwd, sizeof(cwd), "%s", where);
        char* sl = strrchr(cwd, '/');
        if (sl) *sl = '\0';                               // la cartella di segvault.json
        snprintf(key, sizeof(key), "%.4100s#%d", where, i);
        procs_ensure(s->psup, key, nm ? nm : cmd, cmd, cwd, port);
    }
    json_free(j);
}

// P4.24: i pool dei segvault.json senza richieste da php_idle_ms si fermano (ripartono alla richiesta seguente)
static void php_cfg_reap(SvServer* s) {
    double idle = s->cfg.php_idle_ms > 0 ? s->cfg.php_idle_ms : 10 * 60 * 1000.0, now = now_ms();
    FcgiPool* dead[PHP_CFG];
    int nd = 0;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_CFG; i++) {
        PhpCfg* c = &s->pcfg[i];
        if (!c->key || !c->pool || now - c->last < idle) continue;
        for (int r = 0; r < PHP_REFS; r++)
            if (s->php_refs[r].pool == c->pool && !s->php_refs[r].retired) {
                s->php_refs[r].retired = true;
                if (s->php_refs[r].refs <= 0) { dead[nd++] = c->pool; s->php_refs[r].pool = NULL; }
            }
        free(c->key);
        memset(c, 0, sizeof(*c));
    }
    mx_unlock(&s->svc_mx);
    for (int i = 0; i < nd; i++) fcgi_pool_free(dead[i]);
}

// ferma la predefinita e le altre versioni (con richieste in corso: alla fine dell'ultima)
static void svc_php_stop(SvServer* s) {
    FcgiPool* dead[PHP_REFS];
    int nd = 0;
    mx_lock(&s->svc_mx);
    for (int i = 0; i < PHP_REFS; i++) {
        FcgiPool* p = s->php_refs[i].pool;
        if (!p || s->php_refs[i].retired) continue;
        bool ours = p == s->php || p == s->php_xd.pool;
        for (int k = 0; k < s->npv && !ours; k++) ours = p == s->pv[k].pool || p == s->pv[k].xd.pool;
        for (int k = 0; k < PHP_CFG && !ours; k++) ours = p == s->pcfg[k].pool;
        if (!ours) continue;
        s->php_refs[i].retired = true;
        if (s->php_refs[i].refs <= 0) { dead[nd++] = p; s->php_refs[i].pool = NULL; }
    }
    s->php = NULL;
    for (int k = 0; k < s->npv; k++) { s->pv[k].pool = NULL; s->pv[k].failed = false; memset(&s->pv[k].xd, 0, sizeof(PhpXd)); }
    memset(&s->php_xd, 0, sizeof(s->php_xd));          // (Xdebug installato nel frattempo: si riprova)
    for (int k = 0; k < PHP_CFG; k++) { free(s->pcfg[k].key); memset(&s->pcfg[k], 0, sizeof(s->pcfg[k])); }
    s->pcfg_full_warned = false;
    memset(s->pv_warned, 0, sizeof(s->pv_warned));
    mx_unlock(&s->svc_mx);
    for (int i = 0; i < nd; i++) fcgi_pool_free(dead[i]);
}

bool sv_server_service(SvServer* s, SvService svc, bool on, char* err, size_t errsz) {
    err[0] = '\0';
    if (sv_server_service_on(s, svc) == on) return true;
    switch (svc) {
    case SV_SVC_PHP:
        if (!on) { svc_php_stop(s); return true; }
        return svc_php_start(s, err, errsz);
    case SV_SVC_MYSQL:
        if (!on) {
            svc_unpublish(s, &s->mysql_unix_fd, CK_MYSQL);
            svc_unpublish(s, &s->mysql_fd, CK_MYSQL);
            return true;
        }
        return svc_mysql_start(s, err, errsz);
    case SV_SVC_MAIL: {
        bool ok = true;
        if (!on) svc_unpublish(s, &s->mail_fd, CK_SMTP);
        else ok = svc_mail_start(s, err, errsz);
        // mail() di PHP sa dove mandare la posta solo all'avvio dei processi: si riavviano
        if (ok && s->php && s->php_cgi_path) { char e2[300]; svc_php_stop(s); svc_php_start(s, e2, sizeof(e2)); }
        return ok;
    }
    case SV_SVC_HTTPS:
        if (!on) { svc_unpublish(s, &s->https_fd, CK_TLS); return true; }
        return svc_https_start(s, err, errsz);
    case SV_SVC_REDIS:
        if (!on) { svc_unpublish(s, &s->redis_fd, CK_REDIS); return true; }
        return svc_redis_start(s, err, errsz);
    }
    snprintf(err, errsz, "unknown service");
    return false;
}

bool sv_server_service_on(const SvServer* s, SvService svc) {
    switch (svc) {
    case SV_SVC_PHP:   return s->php != NULL;
    case SV_SVC_MYSQL: return s->mysql_fd != BAD_SOCK;
    case SV_SVC_MAIL:  return s->mail_fd != BAD_SOCK;
    case SV_SVC_HTTPS: return s->https_fd != BAD_SOCK;
    case SV_SVC_REDIS: return s->redis_fd != BAD_SOCK;
    }
    return false;
}

SvServer* sv_server_start(const SvServerConfig* cfg, char* err, size_t errsz) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { snprintf(err, errsz, "WSAStartup failed"); return NULL; }
#endif
    // tutte le porte occupate in un messaggio solo (con chi le usa), prima di avviare qualcosa
    if (sv_ports_check(cfg, err, errsz)) {
#ifdef _WIN32
        WSACleanup();
#endif
        return NULL;
    }
    SvServer* s = calloc(1, sizeof(SvServer));
    if (!s) { snprintf(err, errsz, "out of memory"); return NULL; }
    s->listen_fd = BAD_SOCK;
    s->mysql_fd = BAD_SOCK;
    s->mail_fd = BAD_SOCK;
    s->redis_fd = BAD_SOCK;
    s->https_fd = BAD_SOCK;
    s->mysql_unix_fd = BAD_SOCK;
    s->listen6_fd = BAD_SOCK;
    s->cfg = *cfg;
    if (!s->cfg.bind_addr) s->cfg.bind_addr = "127.0.0.1";
    if (!s->cfg.max_body) s->cfg.max_body = 128u << 20;
    s->max_header = s->cfg.max_header ? s->cfg.max_header : MAX_HEADER;
    if (s->max_header < 4096) s->max_header = 4096;
    if (s->cfg.max_clients <= 0) s->cfg.max_clients = cfg->https ? 256 : 64;   // HTTPS: ogni connessione ne usa almeno due
    // budget separati (P2.16): 64 client MySQL inattivi non tolgono più il posto ai siti, e viceversa
    if (s->cfg.max_mysql <= 0) s->cfg.max_mysql = 151;
    if (s->cfg.max_smtp <= 0) s->cfg.max_smtp = 16;
    if (s->cfg.max_clients > 100000) s->cfg.max_clients = 100000;
    if (s->cfg.max_mysql > 100000) s->cfg.max_mysql = 100000;
    if (s->cfg.max_smtp > 10000) s->cfg.max_smtp = 10000;
    s->nslots = s->cfg.max_clients + s->cfg.max_mysql + s->cfg.max_smtp + MAX_REDIS_CONNS;
    s->token      = cfg->token && cfg->token[0] ? strdup(cfg->token) : NULL;
    s->root_pw    = !s->token && cfg->root_password && cfg->root_password[0] ? strdup(cfg->root_password) : NULL;
    s->cors       = cfg->cors_origin && cfg->cors_origin[0] ? strdup(cfg->cors_origin) : NULL;
    s->default_db = cfg->default_db && cfg->default_db[0] ? strdup(cfg->default_db) : NULL;
    if (cfg->static_dir && cfg->static_dir[0]) {
        s->static_dir = strdup(cfg->static_dir);
        size_t l = s->static_dir ? strlen(s->static_dir) : 0;
        while (l > 1 && (s->static_dir[l - 1] == '/' || s->static_dir[l - 1] == '\\')) s->static_dir[--l] = '\0';
    }
    s->conns = malloc(sizeof(sock_t) * (size_t)s->nslots);
    s->conn_kind = calloc((size_t)s->nslots, 1);
    s->conn_addr = calloc((size_t)s->nslots, sizeof(uint64_t));
    s->conn_idle = calloc((size_t)s->nslots, sizeof(*s->conn_idle));
    s->procs = calloc((size_t)s->nslots, sizeof(MyProc));
    s->listen_fd = BAD_SOCK;
    s->mysql_fd = BAD_SOCK;
    mx_init(&s->conn_mx);
    mx_init(&s->exec_mx);
    mx_init(&s->svc_mx);
    mx_init(&s->pv_mx);
    if (!admin_key_load(s)) { snprintf(err, errsz, "cannot create the admin key (random source or %s)", s->cfg.admin_key_file ? s->cfg.admin_key_file : "memory"); sv_server_free(s); return NULL; }
    s->cfg.admin_key_file = NULL;                     // (stringa di chi chiama: serve solo qui)
    #define DUP(x) ((x) && (x)[0] ? strdup(x) : NULL)
    s->php_cgi_path = DUP(cfg->php_cgi);
    if (s->php_cgi_path) fcgi_version_from_path(s->php_cgi_path, s->php_ver, sizeof(s->php_ver));
    // P4.7: le altre versioni (una per maggiore.minore, non quella predefinita)
    for (int i = 0; s->php_cgi_path && i < cfg->n_php_versions && s->npv < PHP_VERS; i++) {
        const SvPhpVersion* v = &cfg->php_versions[i];
        if (!v->version || !v->php_cgi || !fcgi_version_match(v->version, v->version)) continue;
        if (!strcmp(v->php_cgi, s->php_cgi_path)) { if (!s->php_ver[0]) snprintf(s->php_ver, sizeof(s->php_ver), "%s", v->version); continue; }
        if (s->php_ver[0] && fcgi_version_match(v->version, s->php_ver)) continue;
        bool dup = false;
        for (int k = 0; k < s->npv; k++) dup = dup || fcgi_version_match(v->version, s->pv[k].ver);
        if (dup) continue;
        snprintf(s->pv[s->npv].ver, sizeof(s->pv[0].ver), "%s", v->version);
        if (!(s->pv[s->npv].path = strdup(v->php_cgi))) break;
        s->npv++;
    }
    s->cfg.php_versions = NULL;
    s->cfg.n_php_versions = 0;
    s->php_fcgi_addr = DUP(cfg->php_fcgi);
    s->mail_dir = DUP(cfg->mail_dir);
    s->cert_dir = DUP(cfg->cert_dir);
    s->self_exe_path = DUP(cfg->self_exe);
    s->mail_relay = DUP(cfg->mail_relay);
    s->mail_relay_ca = DUP(cfg->mail_relay_ca);
    #undef DUP
    s->cfg.php_cgi = s->cfg.php_fcgi = s->cfg.mail_dir = s->cfg.cert_dir = s->cfg.self_exe = NULL;
    s->cfg.mail_relay = s->cfg.mail_relay_ca = NULL;
    if (!s->conns || !s->conn_kind || !s->conn_idle) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
    for (int i = 0; i < s->nslots; i++) s->conns[i] = BAD_SOCK;
    s->started_ms = now_ms();
    if (s->default_db && !valid_ident(s->default_db)) { snprintf(err, errsz, "invalid default database name"); sv_server_free(s); return NULL; }
    if (cfg->audit_file && cfg->audit_file[0]) {
#ifndef _WIN32
        {   // le query (con i valori): solo il proprietario
            int afd = open(cfg->audit_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
            s->audit = afd >= 0 ? fdopen(afd, "a") : NULL;
            if (afd >= 0 && !s->audit) close(afd);
        }
#else
        s->audit = fopen(cfg->audit_file, "a" SV_FE);
#endif
        if (!s->audit) { snprintf(err, errsz, "cannot open the audit log %.200s: %s", cfg->audit_file, strerror(errno)); sv_server_free(s); return NULL; }
    }
    s->cfg.audit_file = NULL;                              // il file è già aperto: la stringa non serve più
    if (cfg->n_sites > 0) {
        s->sites = calloc((size_t)cfg->n_sites, sizeof(Site));
        if (!s->sites) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
        for (int i = 0; i < cfg->n_sites; i++) {
            const char* nm = cfg->sites[i].name ? cfg->sites[i].name : "";
            const char* tg = cfg->sites[i].target ? cfg->sites[i].target : "";
            Site* st = &s->sites[s->n_sites];
            size_t nl = strlen(nm);
            bool ok = nl > 0 && nl < sizeof(st->name) && nm[0] != '.' && nm[nl - 1] != '.' && !strstr(nm, "..");
            for (size_t k = 0; k < nl && ok; k++) ok = isalnum((unsigned char)nm[k]) || nm[k] == '-' || nm[k] == '_' || nm[k] == '.';
            if (!ok) { snprintf(err, errsz, "invalid site name '%.100s' (letters, digits, '-', '_' and dots)", nm); sv_server_free(s); return NULL; }
            for (size_t k = 0; k <= nl; k++) st->name[k] = (char)tolower((unsigned char)nm[k]);
            if (find_site(s, st->name, nl)) { snprintf(err, errsz, "site '%.100s' given twice", nm); sv_server_free(s); return NULL; }
            const char* pv = cfg->sites[i].php;
            if (pv && pv[0]) {                            // P4.7: "8.3", "8.3.12"
                if (strlen(pv) >= sizeof(st->php) || !fcgi_version_match(pv, pv)) {
                    snprintf(err, errsz, "site %.100s: invalid PHP version '%.30s' (e.g. 8.3)", nm, pv);
                    sv_server_free(s); return NULL;
                }
                snprintf(st->php, sizeof(st->php), "%s", pv);
            }
            if (cfg->sites[i].proc && cfg->sites[i].proc[0] && !(st->proc = strdup(cfg->sites[i].proc))) {
                snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL;
            }
            if (!strncasecmp(tg, "http", 4) || strspn(tg, "0123456789") == strlen(tg) || (strchr(tg, ':') && !path_is(tg, S_IFDIR))) {
                if (!px_parse_target(tg, st->phost, sizeof(st->phost), &st->pport)) {
                    snprintf(err, errsz, "site %.100s: invalid address '%.200s' (e.g. http://127.0.0.1:5173)", nm, tg);
                    sv_server_free(s); return NULL;
                }
            } else {
                if (!path_is(tg, S_IFDIR)) { snprintf(err, errsz, "site %.100s: folder not found: %.200s", nm, tg); sv_server_free(s); return NULL; }
                st->dir = strdup(tg);
                if (!st->dir) { snprintf(err, errsz, "out of memory"); sv_server_free(s); return NULL; }
                size_t dl = strlen(st->dir);
                while (dl > 1 && (st->dir[dl - 1] == '/' || st->dir[dl - 1] == '\\')) st->dir[--dl] = '\0';
            }
            s->n_sites++;
        }
    }
    s->cfg.sites = NULL;
    // P4.10: i processi dei siti partono con il server
    s->psup = procs_create(proc_logged, s);
    for (int i = 0; s->psup && i < s->n_sites; i++)
        if (s->sites[i].proc) {
            char key[160];
            snprintf(key, sizeof(key), "site:%s", s->sites[i].name);
            procs_ensure(s->psup, key, s->sites[i].name, s->sites[i].proc, s->sites[i].dir, s->sites[i].dir ? 0 : s->sites[i].pport);
        }
    // cartella del sito in forma assoluta (DOCUMENT_ROOT di PHP)
    if (s->static_dir) {
        char abs[4096] = "";
#ifdef _WIN32
        if (!_fullpath(abs, s->static_dir, sizeof(abs))) abs[0] = '\0';
        for (char* q = abs; *q; q++) if (*q == '\\') *q = '/';
#else
        if (!realpath(s->static_dir, abs)) abs[0] = '\0';
#endif
        if (!abs[0] && (cfg->php_cgi || cfg->php_fcgi)) { snprintf(err, errsz, "web folder not found: %.200s", s->static_dir); sv_server_free(s); return NULL; }
        size_t al = strlen(abs);
        while (al > 1 && abs[al - 1] == '/') abs[--al] = '\0';
        if (abs[0]) s->doc_root = strdup(abs);
    }
    // BACKUP TO da SQL non può scrivere nelle cartelle servite (CR-B6)
    if (s->static_dir) db_backup_protect(s->static_dir, true);
    for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) db_backup_protect(s->sites[i].dir, true);
    s->bk_protected = true;
    if (cfg->mail && !svc_mail_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if (cfg->redis && !svc_redis_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if (cfg->https && !svc_https_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    if ((s->php_cgi_path || s->php_fcgi_addr) && !cfg->php_start_off && !svc_php_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    {
        const char* ap = cfg->api_prefix ? cfg->api_prefix : API_PREFIX;
        if (!strcmp(ap, "none") || !strcmp(ap, "off")) ap = "";
        while (*ap == '/') ap++;
        size_t l = strlen(ap);
        while (l > 0 && ap[l - 1] == '/') l--;
        bool ok = l < sizeof(s->api) - 2;
        for (size_t i = 0; i < l && ok; i++) {
            char c = ap[i];
            ok = isalnum((unsigned char)c) || c == '/' || c == '_' || c == '-' || c == '.';
            if (c == '.' && (i == 0 || ap[i - 1] == '/')) ok = false;          // niente "/." (file nascosti, "..")
        }
        if (!ok) { snprintf(err, errsz, "invalid API prefix '%.100s' (e.g. /api/v1, /_segvault, none)", cfg->api_prefix); sv_server_free(s); return NULL; }
        if (l) snprintf(s->api, sizeof(s->api), "/%.*s", (int)l, ap);
        s->cfg.api_prefix = NULL;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)cfg->port);
    addr.sin_addr.s_addr = inet_addr(s->cfg.bind_addr);
    if (addr.sin_addr.s_addr == INADDR_NONE && strcmp(s->cfg.bind_addr, "255.255.255.255")) {
        snprintf(err, errsz, "invalid IPv4 address '%s'", s->cfg.bind_addr);
        sv_server_free(s);
        return NULL;
    }
    s->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s->listen_fd == BAD_SOCK) { snprintf(err, errsz, "socket() failed"); sv_server_free(s); return NULL; }
    int one = 1;
#ifndef _WIN32
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));   // riavvio rapido sulla stessa porta
#else
    setsockopt(s->listen_fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
#endif
    if (bind(s->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        snprintf(err, errsz, "cannot listen on %s:%d (port in use?)", s->cfg.bind_addr, cfg->port);
        sv_server_free(s);
        return NULL;
    }
    if (listen(s->listen_fd, 64) != 0) { snprintf(err, errsz, "listen() failed"); sv_server_free(s); return NULL; }
    socklen_t al = sizeof(addr);
    getsockname(s->listen_fd, (struct sockaddr*)&addr, &al);
    s->port = ntohs(addr.sin_port);
    if (cfg->share && cfg->share[0] && s->psup) {         // P4.12: il tunnel pubblico (serve la porta: qui)
        const char* nm = cfg->share;
        bool ok = strlen(nm) < 100;
        for (const char* q = nm; *q && ok; q++) ok = isalnum((unsigned char)*q) || *q == '-' || *q == '_' || *q == '.';
        if (!ok) { snprintf(err, errsz, "--share: invalid site name '%.100s'", nm); sv_server_free(s); return NULL; }
        char cf[1024] = "";
        const char* env = getenv("SEGVAULT_CLOUDFLARED");
        if (env && env[0]) { if (path_is(env, S_IFREG)) snprintf(cf, sizeof(cf), "%s", env); }
        else {
#ifdef _WIN32
            const char* exe_name = "cloudflared.exe";
            char sep = ';';
#else
            const char* exe_name = "cloudflared";
            char sep = ':';
#endif
            const char* path = getenv("PATH");
            while (path && *path && !cf[0]) {
                const char* e = strchr(path, sep);
                size_t l = e ? (size_t)(e - path) : strlen(path);
                char cand[1024];
                snprintf(cand, sizeof(cand), "%.*s/%s", (int)(l < 900 ? l : 900), path, exe_name);
                if (l && path_is(cand, S_IFREG)) snprintf(cf, sizeof(cf), "%s", cand);
                path = e ? e + 1 : NULL;
            }
        }
        if (!cf[0] || strchr(cf, '\'') || strchr(cf, '"')) {
            snprintf(err, errsz, "--share needs cloudflared (https://developers.cloudflare.com/cloudflare-one/connections/connect-networks/downloads/) on the PATH");
            sv_server_free(s);
            return NULL;
        }
        snprintf(s->share_host, sizeof(s->share_host), "%s%s", nm, strchr(nm, '.') ? "" : ".localhost");
        if (!strcmp(nm, "localhost")) snprintf(s->share_host, sizeof(s->share_host), "localhost");
        char cmd[1600];
#ifdef _WIN32
        snprintf(cmd, sizeof(cmd), "\"%s\" tunnel --no-autoupdate --url http://127.0.0.1:%d --http-host-header %s", cf, s->port, s->share_host);
#else
        snprintf(cmd, sizeof(cmd), "'%s' tunnel --no-autoupdate --url http://127.0.0.1:%d --http-host-header %s", cf, s->port, s->share_host);
#endif
        procs_ensure(s->psup, "share", "share", cmd, NULL, 0);
    }
#ifndef _WIN32
    sv_inner_register(s->port, inner_connect, s);      // ponte TLS e stream HTTP/2 in memoria (anche se HTTPS parte dopo)
    s->inner_registered = true;
#endif
    // la stessa porta su IPv6 (solo v6: il socket IPv4 resta com'è). Senza IPv6 nel sistema: niente, come prima
    if (!strcmp(s->cfg.bind_addr, "127.0.0.1") || !strcmp(s->cfg.bind_addr, "0.0.0.0")) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((unsigned short)s->port);
        if (!strcmp(s->cfg.bind_addr, "127.0.0.1")) a6.sin6_addr = in6addr_loopback;
        sock_t f6 = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (f6 != BAD_SOCK) {
            int on = 1;
            setsockopt(f6, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&on, sizeof(on));
#ifndef _WIN32
            setsockopt(f6, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
            if (bind(f6, (struct sockaddr*)&a6, sizeof(a6)) == 0 && listen(f6, 64) == 0) s->listen6_fd = f6;
            else sock_close(f6);
        }
    }
    if (cfg->mysql && !svc_mysql_start(s, err, errsz)) { sv_server_free(s); return NULL; }
    reaper_start(s);
    return s;
}

int sv_server_mysql_port(const SvServer* s) { return s->mysql_fd != BAD_SOCK ? s->mysql_port : 0; }

int sv_server_mail_port(const SvServer* s) { return s->mail_fd != BAD_SOCK ? s->mail_port : 0; }
int sv_server_redis_port(const SvServer* s) { return s->redis_fd != BAD_SOCK ? s->redis_port : 0; }
void sv_server_share_url(SvServer* s, char* out, size_t n) {
    mx_lock(&s->svc_mx);
    snprintf(out, n, "%s", s->share_url);
    mx_unlock(&s->svc_mx);
}

int sv_server_mail_count(SvServer* s) { return s->mail ? mail_count(s->mail) : 0; }

int sv_server_https_port(const SvServer* s) { return s->https_fd != BAD_SOCK ? s->https_port : 0; }

const char* sv_server_tls_info(const SvServer* s) { return s->tls ? s->tls_info : ""; }

const char* sv_server_php(const SvServer* s) {
    if (!s->php) return "";
    if (!s->npv && !s->php_ver[0]) return fcgi_pool_describe(s->php);
    static _Thread_local char d[700];                     // "PHP 8.4: php-cgi ×4 (...); also 8.3 (running), 8.2"
    int n = snprintf(d, sizeof(d), "%s%s%s%s", s->php_ver[0] ? "PHP " : "", s->php_ver, s->php_ver[0] ? ": " : "", fcgi_pool_describe(s->php));
    for (int i = 0; i < s->npv && n > 0 && (size_t)n < sizeof(d); i++)
        n += snprintf(d + n, sizeof(d) - (size_t)n, "%s%s%s", i ? ", " : "; also ", s->pv[i].ver,
                      s->pv[i].pool ? " (running)" : s->pv[i].failed ? " (failed)" : "");
    return d;
}

const char* sv_server_api_prefix(const SvServer* s) { return s->api; }

int sv_server_port(const SvServer* s) { return s->port; }

void sv_server_stop(SvServer* s) { s->stop = 1; }

void sv_server_run(SvServer* s) {
    while (!s->stop) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s->listen_fd, &rd);
        sock_t top = s->listen_fd;
        // servizi accesi e spenti da altri thread: i loro socket si leggono qui, sotto svc_mx
        mx_lock(&s->svc_mx);
        for (int i = 0; i < s->n_to_close; i++) sock_close(s->to_close[i]);
        s->n_to_close = 0;
        sock_t mysql_fd = s->mysql_fd, mail_fd = s->mail_fd, https_fd = s->https_fd, myu_fd = s->mysql_unix_fd, l6_fd = s->listen6_fd;
        sock_t redis_fd = s->redis_fd;
        mx_unlock(&s->svc_mx);
        if (mysql_fd != BAD_SOCK) { FD_SET(mysql_fd, &rd); if (mysql_fd > top) top = mysql_fd; }
        if (myu_fd != BAD_SOCK) { FD_SET(myu_fd, &rd); if (myu_fd > top) top = myu_fd; }
        if (l6_fd != BAD_SOCK) { FD_SET(l6_fd, &rd); if (l6_fd > top) top = l6_fd; }
        if (mail_fd != BAD_SOCK) { FD_SET(mail_fd, &rd); if (mail_fd > top) top = mail_fd; }
        if (https_fd != BAD_SOCK) { FD_SET(https_fd, &rd); if (https_fd > top) top = https_fd; }
        if (redis_fd != BAD_SOCK) { FD_SET(redis_fd, &rd); if (redis_fd > top) top = redis_fd; }
        struct timeval tv = { 0, 200000 };           // si ricontrolla stop 5 volte al secondo
        int r = select((int)top + 1, &rd, NULL, NULL, &tv);
        // watchdog: una richiesta oltre timeout_ms viene interrotta (le SELECT si fermano subito,
        // le modifiche alla fine dello statement in corso)
        mx_lock(&s->conn_mx);
        if (s->cfg.timeout_ms > 0 && s->exec_since > 0 && !s->timed_out && now_ms() - s->exec_since > s->cfg.timeout_ms) {
            s->timed_out = true;
            db_request_cancel();
        }
        mx_unlock(&s->conn_mx);
        db_sync_tick();                              // synchronous = NORMAL: le scritture in autocommit su disco entro 100 ms
        audit_sync_tick(s);
        php_cfg_reap(s);                             // P4.24: pool dei segvault.json fermi da troppo
        procs_tick(s->psup);                         // P4.10: uscita dei processi, riavvii
        if (r <= 0) continue;
        struct sockaddr_storage peer;
        socklen_t pl = sizeof(peer);
        bool is_myu = myu_fd != BAD_SOCK && FD_ISSET(myu_fd, &rd);
        bool is_mysql = is_myu || (mysql_fd != BAD_SOCK && FD_ISSET(mysql_fd, &rd));
        bool is_smtp = !is_mysql && mail_fd != BAD_SOCK && FD_ISSET(mail_fd, &rd);
        bool is_tls = !is_mysql && !is_smtp && https_fd != BAD_SOCK && FD_ISSET(https_fd, &rd);
        bool is_redis = !is_mysql && !is_smtp && !is_tls && redis_fd != BAD_SOCK && FD_ISSET(redis_fd, &rd);
        bool is_v6 = !is_mysql && !is_smtp && !is_tls && !is_redis && l6_fd != BAD_SOCK && FD_ISSET(l6_fd, &rd);
        sock_t fd = accept(is_myu ? myu_fd : is_mysql ? mysql_fd : is_smtp ? mail_fd : is_tls ? https_fd : is_redis ? redis_fd : is_v6 ? l6_fd : s->listen_fd,
                           (struct sockaddr*)&peer, &pl);
        if (fd == BAD_SOCK) continue;
#ifndef _WIN32
        fcntl(fd, F_SETFD, FD_CLOEXEC);              // come i socket in ascolto: mai ereditato da un figlio (P2.10)
#endif
        int one = 1;
        if (!is_myu) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
        // indirizzo remoto: i client non locali hanno al massimo MAX_PER_ADDR connessioni (uno solo non occupa
        // tutti i posti); 127.0.0.0/8, ::1 e il socket Unix no (browser, PHP e strumenti locali)
        uint64_t akey = 0;
        if (!is_myu) {
            const uint8_t* ab = NULL;
            size_t al = 0;
            if (peer.ss_family == AF_INET6) {
                const struct sockaddr_in6* p6 = (const struct sockaddr_in6*)&peer;
                static const uint8_t loop6[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
                static const uint8_t v4map[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
                ab = (const uint8_t*)&p6->sin6_addr; al = 16;
                if (!memcmp(ab, loop6, 16) || (!memcmp(ab, v4map, 12) && ab[12] == 127)) ab = NULL;
            } else if (peer.ss_family == AF_INET) {
                const struct sockaddr_in* p4 = (const struct sockaddr_in*)&peer;
                ab = (const uint8_t*)&p4->sin_addr.s_addr; al = 4;
                if (ab[0] == 127) ab = NULL;
            }
            if (ab) { akey = 1469598103934665603ull; for (size_t i = 0; i < al; i++) akey = (akey ^ ab[i]) * 1099511628211ull; akey |= 1; }
        }
        int slot = take_slot(s, is_mysql ? CK_MYSQL : is_smtp ? CK_SMTP : is_tls ? CK_TLS : is_redis ? CK_REDIS : CK_HTTP, akey);
        mx_lock(&s->conn_mx);
        if (slot >= 0) {
            s->conns[slot] = fd; s->conn_kind[slot] = is_mysql ? CK_MYSQL : is_smtp ? CK_SMTP : is_tls ? CK_TLS : is_redis ? CK_REDIS : CK_HTTP; s->active++;
            if (s->conn_addr) s->conn_addr[slot] = akey;
            atomic_store(&s->conn_idle[slot], 0);
        }
        mx_unlock(&s->conn_mx);
        if (slot < 0 && is_tls) { sock_close(fd); continue; }
        if (slot < 0 && is_redis) { send_all(fd, "-ERR max number of clients reached\r\n", 36); sock_close(fd); continue; }
        if (slot < 0 && is_smtp) {
            send_all(fd, "421 4.3.2 Too many connections\r\n", 33);
            sock_close(fd);
            continue;
        }
        if (slot < 0 && is_mysql) {
            MwOut o = {0};
            mw_err(&o, 1040, "08004", "Too many connections");
            if (!o.oom) send_all(fd, (const char*)o.p, o.n);
            free(o.p);
            sock_close(fd);
            continue;
        }
        if (slot < 0) {
            Response rs = { .close = true };
            json_error(&rs, 503, "too many connections");
            set_timeout(fd, 1000);
            send_response(s, fd, NULL, &rs);
            free(rs.body.data);
            sock_close(fd);
            continue;
        }
        Conn* c = malloc(sizeof(Conn));
        if (c) {
            c->s = s; c->fd = fd; c->slot = slot; c->mysql = is_mysql; c->smtp = is_smtp; c->tls = is_tls; c->https = false; c->mytls = NULL;
            c->redis = is_redis;
            c->unix_sock = is_myu;
            if (is_myu) { snprintf(c->client, sizeof(c->client), "127.0.0.1"); c->client_port = 0; }   // socket Unix: locale
            else if (peer.ss_family == AF_INET6) {
                const struct sockaddr_in6* p6 = (const struct sockaddr_in6*)&peer;
                if (!inet_ntop(AF_INET6, &p6->sin6_addr, c->client, sizeof(c->client))) snprintf(c->client, sizeof(c->client), "::");
                c->client_port = ntohs(p6->sin6_port);
            } else {
                const struct sockaddr_in* p4 = (const struct sockaddr_in*)&peer;
                const unsigned char* ip = (const unsigned char*)&p4->sin_addr.s_addr;
                snprintf(c->client, sizeof(c->client), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
                c->client_port = ntohs(p4->sin_port);
            }
        }
        if (!c || !spawn(c)) {
            mx_lock(&s->conn_mx);
            s->conns[slot] = BAD_SOCK;
            s->active--;
            mx_unlock(&s->conn_mx);
            sock_close(fd);
            free(c);
        }
    }
}

void sv_server_free(SvServer* s) {
    if (!s) return;
    procs_free(s->psup);                                  // P4.10: i processi dei siti (con i loro figli), finché il registro c'è
    s->psup = NULL;
    if (!s) return;
    if (s->bk_protected) {
        if (s->static_dir) db_backup_protect(s->static_dir, false);
        for (int i = 0; i < s->n_sites; i++) if (s->sites[i].dir) db_backup_protect(s->sites[i].dir, false);
    }
    for (int i = 0; i < QCURSORS; i++) if (s->cursors[i].r) qcursor_drop(&s->cursors[i]);
    s->stop = 1;
    reaper_join(s);
    if (s->listen_fd != BAD_SOCK) sock_close(s->listen_fd);
    if (s->listen6_fd != BAD_SOCK) sock_close(s->listen6_fd);
    if (s->mysql_unix_fd != BAD_SOCK) { sock_close(s->mysql_unix_fd); if (s->cfg.mysql_socket) unlink(s->cfg.mysql_socket); }
    if (s->mysql_fd != BAD_SOCK) sock_close(s->mysql_fd);
    if (s->mail_fd != BAD_SOCK) sock_close(s->mail_fd);
    if (s->redis_fd != BAD_SOCK) sock_close(s->redis_fd);
    if (s->https_fd != BAD_SOCK) sock_close(s->https_fd);
    for (int i = 0; i < s->n_to_close; i++) sock_close(s->to_close[i]);
    if (s->inner_registered) { sv_inner_unregister(s->port); s->inner_registered = false; }   // nessuna nuova
    // le connessioni aperte vengono interrotte; si aspetta che i thread finiscano
    for (int tries = 0; s->conns; tries++) {
        mx_lock(&s->conn_mx);
        int active = s->active;
        if (tries == 0)
            for (int i = 0; i < s->nslots; i++)
                if (s->conns[i] != BAD_SOCK) shutdown(s->conns[i], 2);   // SHUT_RDWR / SD_BOTH
        mx_unlock(&s->conn_mx);
        if (active == 0) break;
        if (tries == 500 && !s->cfg.quiet) fprintf(stderr, "[segvault-server] waiting for %d connection(s) to finish...\n", active);
        // un thread fermo in uno statement lungo: dopo 30 s non si libera ciò che usa ancora. Il motore resta
        // coerente: db_shutdown aspetta lo statement, tiene il log se una transazione è aperta (il prossimo
        // avvio la annulla) e da lì in poi ogni chiamata al motore risponde con un errore
        if (tries > 3000) return;
        sleep_ms(10);
    }
#ifndef _WIN32
    inner_pool_stop(s);
#endif
    for (int i = 0; i < SV_MAX_SESSIONS; i++)            // le transazioni rimaste aperte si annullano
        if (s->sess[i].db) { db_session_end(s->sess[i].db); s->sess[i].db = NULL; }
    mx_destroy(&s->conn_mx);
    mx_destroy(&s->exec_mx);
    mx_destroy(&s->svc_mx);
    free(s->conns);
    free(s->token);
    if (s->root_pw) { memset(s->root_pw, 0, strlen(s->root_pw)); free(s->root_pw); }
    free(s->cors);
    free(s->default_db);
    free(s->static_dir);
    free(s->doc_root);
    for (int i = 0; i < s->n_sites; i++) { free(s->sites[i].dir); free(s->sites[i].proc); }
    free(s->sites);
    for (int i = 0; i < s->n_proc_roots; i++) free(s->proc_roots[i]);
    for (int i = 0; i < PHP_REFS; i++) if (s->php_refs[i].pool) fcgi_pool_free(s->php_refs[i].pool);   // s->php e le altre versioni
    for (int i = 0; i < s->npv; i++) free(s->pv[i].path);
    free(s->php_cgi_path);
    free(s->php_fcgi_addr);
    free(s->mail_dir);
    free(s->mail_relay);
    free(s->mail_relay_ca);
    for (int k = 0; k < PHP_CFG; k++) free(s->pcfg[k].key);
    free(s->cert_dir);
    free(s->self_exe_path);
    free(s->conn_kind);
    free(s->conn_addr);
    free((void*)s->conn_idle);
    free(s->procs);
    mail_store_free(s->mail);
    resp_store_free(s->redis);                           // P4.11 (le connessioni sono già finite)
    tls_free(s->tls);
    if (s->audit) fclose(s->audit);
    free(s);
#ifdef _WIN32
    WSACleanup();
#endif
}

void sv_server_stats(SvServer* s, SvStats* out) {
    mx_lock(&s->conn_mx);
    out->requests    = s->n_requests;
    out->errors      = s->n_errors;
    out->rows_sent   = s->n_rows;
    out->connections = s->active;
    out->busy        = s->exec_since > 0;
    out->uptime_s    = (now_ms() - s->started_ms) / 1000.0;
    mx_unlock(&s->conn_mx);
}

int sv_server_series(SvServer* s, SvBucket* out, int n) {
    if (n > SV_SERIES_MAX) n = SV_SERIES_MAX;
    mx_lock(&s->conn_mx);
    long long now = (long long)((now_ms() - s->started_ms) / 1000.0);
    for (int i = 0; i < n; i++) {
        long long sec = now - (n - 1) + i;
        out[i] = (SvBucket){ .sec = sec };
        if (sec < 0) continue;
        const SvBucket* b = &s->series[sec % SV_SERIES_MAX];
        if (b->sec == sec) out[i] = *b;
    }
    mx_unlock(&s->conn_mx);
    return n;
}

int sv_server_recent(SvServer* s, SvLogEntry* out, int max) {
    mx_lock(&s->conn_mx);
    int n = 0;
    for (long long q = s->n_requests; q >= 1 && n < max && n < SV_LOG_MAX; q--)
        out[n++] = s->log[(q - 1) % SV_LOG_MAX];
    mx_unlock(&s->conn_mx);
    return n;
}

bool sv_random_token(char* out, int bytes) {
    unsigned char raw[64];
    if (bytes <= 0 || bytes > (int)sizeof(raw)) return false;
#ifdef _WIN32
    for (int i = 0; i < bytes; i += 4) {
        unsigned int v;
        if (rand_s(&v) != 0) return false;
        for (int k = 0; k < 4 && i + k < bytes; k++) raw[i + k] = (unsigned char)(v >> (8 * k));
    }
#else
    FILE* f = fopen("/dev/urandom", "rb" SV_FE);
    if (!f) return false;
    size_t got = fread(raw, 1, (size_t)bytes, f);
    fclose(f);
    if (got != (size_t)bytes) return false;
#endif
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < bytes; i++) { out[2 * i] = hex[raw[i] >> 4]; out[2 * i + 1] = hex[raw[i] & 15]; }
    out[2 * bytes] = '\0';
    return true;
}

bool sv_root_password(const char* data_dir, bool create, char* out, size_t n, bool* created) {
    if (created) *created = false;
    if (!data_dir || !out || n < 21) return false;
    char path[1200];
    snprintf(path, sizeof(path), "%s/root-password", data_dir);
    FILE* f = fopen(path, "rb" SV_FE);
    if (f) {
        char buf[256];
        size_t l = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[l] = '\0';
        while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r' || buf[l - 1] == ' ')) buf[--l] = '\0';
        if (!l || l >= n) return false;
        memcpy(out, buf, l + 1);
        memset(buf, 0, sizeof(buf));
        return true;
    }
    if (!create) return false;
    char pw[24];
    if (!sv_random_token(pw, 10)) return false;           // 20 cifre esadecimali: 80 bit
#ifdef _WIN32
    f = fopen(path, "wb");
    if (!f) return false;
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);   // solo il proprietario, mai sovrascritto
    f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f) { if (fd >= 0) close(fd); return false; }
#endif
    bool ok = fprintf(f, "%s\n", pw) > 0;
    ok = fclose(f) == 0 && ok;
#ifdef _WIN32
    if (ok) sv_win_private(path, 0);
#endif
    if (!ok) { remove(path); return false; }
    snprintf(out, n, "%s", pw);
    if (created) *created = true;
    return true;
}

bool sv_local_ip(char* out, size_t n) {
    // l'indirizzo con cui questa macchina esce in rete: un socket UDP "connesso" non invia nulla
    sock_t fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd == BAD_SOCK) return false;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    a.sin_addr.s_addr = inet_addr("192.0.2.1");          // TEST-NET: mai raggiunto davvero
    bool ok = connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0;
    socklen_t al = sizeof(a);
    if (ok) ok = getsockname(fd, (struct sockaddr*)&a, &al) == 0 && a.sin_addr.s_addr != 0;
    sock_close(fd);
    if (ok) {
        const unsigned char* ip = (const unsigned char*)&a.sin_addr.s_addr;
        snprintf(out, n, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    }
    return ok;
}
