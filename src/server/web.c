/*
SCOPO: siti web: file statici, PHP con FastCGI (anche in streaming), siti per nome (virtual host), elenco delle cartelle, cruscotto.
       Diviso da server.c (CR-M6); i tipi comuni stanno in server_int.h.
*/
#ifdef _WIN32
  #define _CRT_RAND_S
#endif
#include "server_int.h"
#include "app_icon_png.h"   // tools/app_icon.sh

// ── file statici (una web app servita dallo stesso server: niente CORS) ──

static const char* mime_of(const char* path) {
    const char* dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    static const char* const map[][2] = {
        { ".html", "text/html; charset=utf-8" }, { ".htm", "text/html; charset=utf-8" },
        { ".js", "text/javascript; charset=utf-8" }, { ".mjs", "text/javascript; charset=utf-8" },
        { ".css", "text/css; charset=utf-8" }, { ".json", "application/json" }, { ".map", "application/json" },
        { ".webmanifest", "application/manifest+json" }, { ".xml", "application/xml" }, { ".rss", "application/rss+xml" },
        { ".atom", "application/atom+xml" }, { ".csv", "text/csv; charset=utf-8" }, { ".md", "text/markdown; charset=utf-8" },
        { ".txt", "text/plain; charset=utf-8" }, { ".sql", "text/plain; charset=utf-8" }, { ".ics", "text/calendar" },
        { ".svg", "image/svg+xml" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
        { ".gif", "image/gif" }, { ".ico", "image/x-icon" }, { ".webp", "image/webp" }, { ".avif", "image/avif" },
        { ".bmp", "image/bmp" }, { ".tif", "image/tiff" }, { ".tiff", "image/tiff" },
        { ".woff2", "font/woff2" }, { ".woff", "font/woff" }, { ".ttf", "font/ttf" }, { ".otf", "font/otf" },
        { ".mp4", "video/mp4" }, { ".m4v", "video/mp4" }, { ".webm", "video/webm" }, { ".ogv", "video/ogg" }, { ".mov", "video/quicktime" },
        { ".mp3", "audio/mpeg" }, { ".m4a", "audio/mp4" }, { ".ogg", "audio/ogg" }, { ".oga", "audio/ogg" }, { ".wav", "audio/wav" },
        { ".flac", "audio/flac" }, { ".opus", "audio/opus" }, { ".vtt", "text/vtt; charset=utf-8" },
        { ".pdf", "application/pdf" }, { ".zip", "application/zip" }, { ".gz", "application/gzip" }, { ".tar", "application/x-tar" },
        { ".7z", "application/x-7z-compressed" }, { ".wasm", "application/wasm" },
        { ".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" },
        { ".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
        { ".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcasecmp(dot, map[i][0])) return map[i][1];
    return "application/octet-stream";
}

bool path_is(const char* path, int kind) {     // kind: S_IFREG o S_IFDIR
    struct stat st;
    return stat(path, &st) == 0 && (int)(st.st_mode & S_IFMT) == kind;
}

// dimensione e ora di modifica (anche file oltre 2 GB su Windows)
static bool file_info(const char* path, long long* size, long long* mtime) {
#ifdef _WIN32
    struct __stat64 st;
    if (_stat64(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return false;
#else
    struct stat st;
    if (stat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return false;
#endif
    *size = (long long)st.st_size;
    *mtime = (long long)st.st_mtime;
    return true;
}

// data HTTP (RFC 9110): "Sun, 06 Nov 1994 08:49:37 GMT", indipendente dalla lingua del sistema
static void http_date(long long t, char* out, size_t n) {
    static const char* const D[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* const M[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    time_t tt = (time_t)t;
    struct tm g;
#ifdef _WIN32
    gmtime_s(&g, &tt);
#else
    gmtime_r(&tt, &g);
#endif
    snprintf(out, n, "%s, %02d %s %04d %02d:%02d:%02d GMT", D[g.tm_wday % 7], g.tm_mday, M[g.tm_mon % 12],
             g.tm_year + 1900, g.tm_hour, g.tm_min, g.tm_sec);
}

// "bytes=a-b" | "bytes=a-" | "bytes=-n" (un solo intervallo). 1 = ok, 0 = da ignorare (file intero), -1 = 416
static int parse_range(const char* r, long long size, long long* from, long long* len) {
    if (strncmp(r, "bytes=", 6) || strchr(r, ',')) return 0;    // più intervalli: si manda tutto (consentito)
    const char* p = r + 6;
    char* e;
    if (*p == '-') {
        long long n = strtoll(p + 1, &e, 10);
        if (e == p + 1 || *e || n <= 0) return n == 0 && e != p + 1 && !*e ? -1 : 0;
        if (n > size) n = size;
        if (size == 0) return -1;
        *from = size - n; *len = n;
        return 1;
    }
    long long a = strtoll(p, &e, 10);
    if (e == p || *e != '-' || a < 0) return 0;
    const char* q = e + 1;
    long long b = size - 1;
    if (*q) { b = strtoll(q, &e, 10); if (e == q || *e || b < a) return 0; }
    if (a >= size) return -1;
    if (b >= size) b = size - 1;
    *from = a; *len = b - a + 1;
    return 1;
}

// una delle etichette di If-None-Match ("*", "x", W/"x", separate da virgole)
static bool etag_matches(const char* list, const char* etag) {
    if (!list[0]) return false;
    if (!strcmp(list, "*")) return true;
    const char* bare = etag + (etag[0] == 'W' ? 2 : 0);
    for (const char* p = list; (p = strstr(p, bare)); p += strlen(bare)) {
        char after = p[strlen(bare)];
        if (after == '\0' || after == ',' || after == ' ') return true;
    }
    return false;
}

void set_own_headers(Response* rs, const char* text) {
    free(rs->own_headers);
    rs->own_headers = strdup(text);
    rs->extra_headers = rs->own_headers;
}

// 404 del sito: la pagina 404.html della cartella, se c'è
static void web_not_found(const Request* rq, Response* rs) {
    char p[4300];
    snprintf(p, sizeof(p), "%s/404.html", rq->root ? rq->root : ".");
    FILE* f = fopen(p, "rb" SV_FE);
    if (!f) { json_error(rs, 404, "not found"); return; }
    char chunk[65536];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 && rs->body.len < (1u << 20)) jb_raw(&rs->body, chunk, got);
    fclose(f);
    rs->status = 404;
    rs->content_type = "text/html; charset=utf-8";
}

// file statico: 304 se il browser l'ha già, 206 per un intervallo (video, download ripresi), altrimenti
// tutto; i testi piccoli vengono compressi da send_response, gli altri inviati a pezzi
static void serve_file(SvServer* s, const Request* rq, Response* rs, const char* full) {
    long long size, mtime;
    if (!file_info(full, &size, &mtime)) { web_not_found(rq, rs); return; }
    const char* ctype = mime_of(full);
    bool range = rq->range[0] && !strcmp(rq->method, "GET");
    bool gz = rq->accept_gzip && !range && compressible(ctype) && size >= GZIP_MIN && size <= (long long)GZIP_MAX;
    char etag[64], lm[40], hdr[400];
    snprintf(etag, sizeof(etag), "\"%llx-%llx%s\"", (unsigned long long)size, (unsigned long long)mtime, gz ? "-gz" : "");
    http_date(mtime, lm, sizeof(lm));
    int hl = snprintf(hdr, sizeof(hdr), "ETag: %s\r\nLast-Modified: %s\r\nCache-Control: no-cache\r\nAccept-Ranges: bytes\r\n", etag, lm);

    // già nella cache del browser (no-cache: chiede ogni volta, ma riceve il file solo se è cambiato)
    if (etag_matches(rq->if_none_match, etag) || (!rq->if_none_match[0] && rq->if_modified_since[0] && !strcmp(rq->if_modified_since, lm))) {
        rs->status = 304;
        rs->content_type = ctype;
        set_own_headers(rs, hdr);
        return;
    }
    long long from = 0, len = size;
    int r = range ? parse_range(rq->range, size, &from, &len) : 0;
    if (r < 0) {
        snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "Content-Range: bytes */%lld\r\n", size);
        set_own_headers(rs, hdr);
        rs->status = 416;
        rs->content_type = "text/plain; charset=utf-8";
        jb_lit(&rs->body, "range not satisfiable\n");
        return;
    }
    FILE* f = fopen(full, "rb" SV_FE);
    if (!f) { web_not_found(rq, rs); return; }
    if (r > 0) snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "Content-Range: bytes %lld-%lld/%lld\r\n", from, from + len - 1, size);
    set_own_headers(rs, hdr);
    rs->status = r > 0 ? 206 : 200;
    rs->content_type = ctype;
    if (gz) {                                              // in memoria: send_response lo comprime
        char chunk[65536];
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) jb_raw(&rs->body, chunk, got);
        fclose(f);
        if (rs->body.oom) json_error(rs, 500, "out of memory");
        return;
    }
    rs->file = f;
    rs->file_off = from;
    rs->file_len = len;
}

// ── PHP (FastCGI) ───────────────────────────────────────────────

#define MAX_CGI_PARAMS 160

// risposta CGI di PHP (intestazioni, riga vuota, corpo) -> Response
// fine delle intestazioni CGI: *hl = byte delle intestazioni, *skip = la riga vuota; false se non ancora arrivate
static bool cgi_head_end(const JsonBuf* out, size_t* hl, size_t* skip) {
    for (size_t i = 0; i < out->len; i++) {
        if (out->data[i] != '\n') continue;
        if (i + 1 < out->len && out->data[i + 1] == '\n') { *hl = i + 1; *skip = 1; return true; }
        if (i + 2 < out->len && out->data[i + 1] == '\r' && out->data[i + 2] == '\n') { *hl = i + 1; *skip = 2; return true; }
    }
    return false;
}

static void cgi_response(Response* rs, JsonBuf* out) {
    size_t hl = 0, skip = 0;
    cgi_head_end(out, &hl, &skip);
    if (!hl) {
        free(out->data);
        json_error(rs, 502, "PHP sent no headers");
        return;
    }
    JsonBuf hb = {0};
    int status = 0;
    bool location = false;
    rs->ctype[0] = '\0';
    char* p = out->data;
    char* end = out->data + hl;
    while (p < end) {
        char* e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        size_t l = (size_t)(e - p);
        if (l > 0 && p[l - 1] == '\r') l--;
        char* colon = memchr(p, ':', l);
        if (colon && colon > p) {
            size_t nl = (size_t)(colon - p);
            char* v = colon + 1;
            while (v < p + l && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)(p + l - v);
            #define IS(name) (nl == sizeof(name) - 1 && !strncasecmp(p, name, nl))
            if (IS("Status")) status = atoi(v);
            else if (IS("Content-Type")) snprintf(rs->ctype, sizeof(rs->ctype), "%.*s", (int)vl, v);
            else if (IS("Content-Length") || IS("Connection") || IS("Transfer-Encoding") || IS("Keep-Alive")) {}
            else {
                if (IS("Location")) location = true;
                jb_raw(&hb, p, nl);
                jb_lit(&hb, ": ");
                jb_raw(&hb, v, vl);
                jb_lit(&hb, "\r\n");
            }
            #undef IS
        }
        p = e + 1;
    }
    if (status < 100 || status > 999) status = location ? 302 : 200;
    size_t body_at = hl + skip;
    memmove(out->data, out->data + body_at, out->len - body_at);
    out->len -= body_at;
    free(rs->body.data);
    rs->body = *out;
    rs->status = status;
    rs->content_type = rs->ctype[0] ? rs->ctype : "text/html; charset=UTF-8";
    if (hb.oom) { free(hb.data); hb.data = NULL; }
    rs->own_headers = hb.data;                 // NUL-terminato da jb_raw
    rs->extra_headers = rs->own_headers;
}


// ── risposte di PHP in streaming ──
// Una risposta piccola resta in memoria (Content-Length, gzip). Quando supera PHP_STREAM_AT, o è un
// flusso di eventi (text/event-stream, "X-Accel-Buffering: no"), parte subito a pezzi (chunked):
// download ed export grandi senza tenerli in memoria, flush() e Server-Sent Events da PHP.
#define PHP_STREAM_AT (256 * 1024)

typedef struct {
    SvServer*      s;
    const Request* rq;
    Response*      rs;
    bool           started, failed;
} PhpStream;

static bool send_chunk(sock_t fd, bool chunked, const char* p, size_t n) {
    if (!n) return true;
    if (!chunked) return send_all(fd, p, n);
    char h[24];
    int hl = snprintf(h, sizeof(h), "%llx\r\n", (unsigned long long)n);
    return send_all(fd, h, (size_t)hl) && send_all(fd, p, n) && send_all(fd, "\r\n", 2);
}

static bool php_on_output(void* ctx, JsonBuf* out) {
    PhpStream* ps = ctx;
    if (ps->failed) return false;
    bool chunked = !ps->rq->http10;
    if (ps->started) {
        bool ok = send_chunk(ps->rq->fd, chunked, out->data, out->len);
        ps->rs->streamed_bytes += (long long)out->len;
        out->len = 0;
        if (!ok) ps->failed = true;
        return ok;
    }
    size_t hl, skip;
    if (!cgi_head_end(out, &hl, &skip)) return true;           // intestazioni non ancora complete
    char head[8192];
    size_t n = hl < sizeof(head) - 1 ? hl : sizeof(head) - 1;
    for (size_t i = 0; i < n; i++) head[i] = (char)tolower((unsigned char)out->data[i]);
    head[n] = '\0';
    bool events = strstr(head, "text/event-stream") || strstr(head, "x-accel-buffering: no");
    if (!events && out->len < PHP_STREAM_AT) return true;
    JsonBuf all = *out;                                         // cgi_response prende il buffer
    memset(out, 0, sizeof(*out));
    Response* rs = ps->rs;
    cgi_response(rs, &all);
    if (rs->status == 204 || rs->status == 304 || rs->status < 200) return true;   // niente corpo: via normale
    JsonBuf h = {0};
    jb_printf(&h, "HTTP/1.1 %d %s\r\nServer: SegVault/" SV_VERSION_STR "\r\nContent-Type: %s\r\n%s"
                  "X-Content-Type-Options: nosniff\r\n",
              rs->status, status_text(rs->status), rs->content_type,
              chunked ? "Transfer-Encoding: chunked\r\n" : "Connection: close\r\n");
    if (chunked) jb_printf(&h, "Connection: %s\r\n", ps->rq->keep_alive && !ps->s->stop ? "keep-alive" : "close");
    if (events) jb_lit(&h, "X-Accel-Buffering: no\r\n");
    if (rs->extra_headers) jb_raw(&h, rs->extra_headers, strlen(rs->extra_headers));
    jb_lit(&h, "\r\n");
    bool ok = !h.oom && send_all(ps->rq->fd, h.data, h.len) && send_chunk(ps->rq->fd, chunked, rs->body.data, rs->body.len);
    free(h.data);
    ps->started = true;
    rs->streamed = true;
    rs->streamed_bytes = (long long)rs->body.len;
    rs->body.len = 0;
    if (!ok) ps->failed = true;
    return ok;
}

FcgiPool* php_acquire(SvServer* s, const char* want, char* used, size_t un, char* err, size_t errsz);
FcgiPool* php_xd_swap(SvServer* s, FcgiPool* base, const char* ver);
FcgiPool* php_cfg_swap(SvServer* s, FcgiPool* base, const char* extra, const char* ver, const char* where);
bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn);
const Site* find_site(SvServer* s, const char* name, size_t n);
bool php_xdebug_trigger(const Request* rq);
bool client_is_local(const Request* rq);
void php_wanted(SvServer* s, const Request* rq, char* out, size_t n);
void php_release(SvServer* s, FcgiPool* p);

// script: percorso nel sito ("/blog/index.php"); info: PATH_INFO ("" se manca)
// variabili CGI di una richiesta (le stesse per PHP via FastCGI e per i programmi CGI)
typedef struct {
    FcgiParam pr[MAX_CGI_PARAMS];
    int       n;
    char      filename[4096], translated[4096], port[16], rport[16], clen[24], server_name[256];
    char*     names;                      // testi delle intestazioni HTTP_* (liberare con free)
} CgiVars;

static void cgi_vars(SvServer* s, Request* rq, const char* script, const char* info, CgiVars* v) {
    char* filename = v->filename; char* translated = v->translated; char* port = v->port; char* rport = v->rport;
    char* clen = v->clen; char* server_name = v->server_name;
    translated[0] = '\0';
    snprintf(filename, sizeof(v->filename), "%s%s", rq->root_abs, script);
    if (info[0]) snprintf(translated, sizeof(v->translated), "%s%s", rq->root_abs, info);
    snprintf(port, sizeof(v->port), "%d", s->port);
    snprintf(rport, sizeof(v->rport), "%d", rq->client_port);
    snprintf(clen, sizeof(v->clen), "%llu", (unsigned long long)rq->body_len);   // non %zu: la printf di msvcrt non lo conosce
    snprintf(server_name, sizeof(v->server_name), "%s", rq->host[0] ? rq->host : s->cfg.bind_addr);
    char* colon = server_name[0] == '[' ? strchr(server_name, ']') : server_name;   // senza la porta
    if (colon && (colon = strchr(colon, ':'))) *colon = '\0';

    FcgiParam* pr = v->pr;
    int n = 0;
    #define P(k, v) do { if (n < MAX_CGI_PARAMS) { pr[n].name = (k); pr[n].value = (v); n++; } } while (0)
    P("GATEWAY_INTERFACE", "CGI/1.1");
    P("SERVER_SOFTWARE", "SegVault/" SV_VERSION_STR);
    P("SERVER_PROTOCOL", rq->http10 ? "HTTP/1.0" : "HTTP/1.1");
    P("SERVER_NAME", server_name);
    P("SERVER_ADDR", s->cfg.bind_addr);
    if (rq->https) snprintf(port, sizeof(v->port), "%d", rq->https_port);
    P("SERVER_PORT", port);
    P("REQUEST_SCHEME", rq->https ? "https" : "http");
    if (rq->https) P("HTTPS", "on");
    P("REQUEST_METHOD", rq->method);
    P("REQUEST_URI", rq->uri);
    P("QUERY_STRING", rq->query);
    P("DOCUMENT_ROOT", rq->root_abs);
    P("SCRIPT_NAME", script);
    P("SCRIPT_FILENAME", filename);
    if (info[0]) { P("PATH_INFO", info); P("PATH_TRANSLATED", translated); }
    P("REMOTE_ADDR", rq->client ? rq->client : "");
    P("REMOTE_PORT", rport);
    P("REDIRECT_STATUS", "200");                 // php-cgi con cgi.force_redirect lo richiede
    if (rq->has_length || rq->body_len) P("CONTENT_LENGTH", clen);
    if (rq->content_type[0]) P("CONTENT_TYPE", rq->content_type);

    // intestazioni della richiesta -> HTTP_NOME (in un solo blocco liberato alla fine)
    size_t hlen = rq->headers ? strlen(rq->headers) : 0;
    char* names = hlen ? malloc(hlen * 2 + 16) : NULL;
    size_t used = 0;
    for (char* line = names ? rq->headers : NULL; line && *line; ) {
        char* e = strstr(line, "\r\n");
        size_t l = e ? (size_t)(e - line) : strlen(line);
        char* c = memchr(line, ':', l);
        if (c && c > line) {
            size_t nl = (size_t)(c - line);
            // Content-Type / Length hanno già le loro variabili; Proxy aprirebbe la falla "httpoxy"
            bool skip = (nl == 12 && !strncasecmp(line, "Content-Type", 12)) || (nl == 14 && !strncasecmp(line, "Content-Length", 14)) ||
                        (nl == 5 && !strncasecmp(line, "Proxy", 5)) ||
                        (nl == 17 && !strncasecmp(line, "Transfer-Encoding", 17));   // il corpo arriva già decodificato
            if (!skip && used + nl + 6 + l + 2 < hlen * 2 + 16) {
                char* nm = names + used;
                memcpy(nm, "HTTP_", 5);
                for (size_t i = 0; i < nl; i++) {
                    char ch = line[i];
                    nm[5 + i] = ch == '-' ? '_' : (char)toupper((unsigned char)ch);
                }
                nm[5 + nl] = '\0';
                used += 5 + nl + 1;
                const char* hv = c + 1;
                while (*hv == ' ' || *hv == '\t') hv++;
                size_t vl = (size_t)(line + l - hv);
                while (vl > 0 && (hv[vl - 1] == ' ' || hv[vl - 1] == '\t')) vl--;
                char* vv = names + used;
                memcpy(vv, hv, vl);
                vv[vl] = '\0';
                used += vl + 1;
                bool dup = false;
                for (int i = 0; i < n; i++) if (!strcmp(pr[i].name, nm)) dup = true;   // primo valore vince
                if (!dup) P(nm, vv);
            }
        }
        line = e ? e + 2 : NULL;
    }
    #undef P
    v->n = n;
    v->names = names;
}

static void run_php(SvServer* s, Request* rq, Response* rs, const char* script, const char* info) {
    CgiVars* cv = malloc(sizeof(CgiVars));
    if (!cv) { json_error(rs, 500, "out of memory"); return; }
    cgi_vars(s, rq, script, info, cv);
    FcgiParam* pr = cv->pr;
    int n = cv->n;
    char* names = cv->names;

    JsonBuf out = {0}, errout = {0};
    char err[256];
    PhpStream ps = { s, rq, rs, false, false };
    bool head = !strcmp(rq->method, "HEAD");
    rs->svc = "php";
    char want[24], used[24];
    php_wanted(s, rq, want, sizeof(want));                // P4.7: versione del sito
    // P4.24: segvault.json del progetto: la sua versione (dopo --site-php, prima di .php-version) e le sue impostazioni
    char mver[24], mextra[16384], mwhere[4200];          // (il file è al massimo 16 KB)
    if (php_manifest(rq->root, mver, sizeof(mver), mextra, sizeof(mextra), mwhere, sizeof(mwhere)) && mver[0]) {
        const Site* mst = rq->site[0] ? find_site(s, rq->site, strlen(rq->site)) : NULL;
        if (!(mst && mst->php[0])) snprintf(want, sizeof(want), "%s", mver);
    }
    err[0] = '\0';
    FcgiPool* pool = php_acquire(s, want, used, sizeof(used), err, sizeof(err));
    if (pool && mextra[0]) pool = php_cfg_swap(s, pool, mextra, used, mwhere);
    // P4.8: la richiesta vuole il debugger. Solo da questo computer: con l'accesso dalla rete locale chiunque altro
    // potrebbe fermare l'IDE sui breakpoint o avere le pagine d'errore di xdebug.mode=develop (valori delle variabili)
    if (pool && client_is_local(rq) && php_xdebug_trigger(rq)) pool = php_xd_swap(s, pool, used);
    int r = pool ? fcgi_request(pool, pr, n, rq->body, rq->body_len, s->cfg.timeout_ms, 0, &out, &errout, err, sizeof(err),
                                head ? NULL : php_on_output, &ps)
                 : (err[0] ? 0 : snprintf(err, sizeof(err), "PHP was turned off"),
                    !strcmp(err, "PHP was turned off") ? 503 : 502);   // (502: la versione del sito non parte)
    if (pool) php_release(s, pool);
    free(names);
    free(cv);
    if (ps.started) {                         // risposta già partita: si chiude il flusso (o la connessione)
        free(out.data);
        if (r == 0 && !rq->http10) { if (!send_all(rq->fd, "0\r\n\r\n", 5)) rs->close = true; }
        else rs->close = true;
        if (r) fprintf(stderr, "[php] %s: %s (response cut)\n", script, err);
        if (errout.len && !errout.oom) {
            jb_raw(&errout, "", 1);
            if (!s->cfg.quiet) fprintf(stderr, "[php] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
            one_line(rs->detail, sizeof(rs->detail), errout.data);
        } else snprintf(rs->detail, sizeof(rs->detail), "php %s (streamed)", script);
        free(errout.data);
        return;
    }
    if (errout.len && !errout.oom) {
        jb_raw(&errout, "", 1);
        if (!s->cfg.quiet) fprintf(stderr, "[php] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
    }
    if (r) {
        free(out.data);
        json_error(rs, r, "PHP: %s", err);
        free(errout.data);
        return;
    }
    cgi_response(rs, &out);
    if (errout.len && !errout.oom) one_line(rs->detail, sizeof(rs->detail), errout.data);
    else snprintf(rs->detail, sizeof(rs->detail), "php %s", script);
    free(errout.data);
}


// programma CGI (Perl, Python, Ruby, .cgi): stesse variabili di PHP, una esecuzione per richiesta
static void run_cgi(SvServer* s, Request* rq, Response* rs, const char* script, const char* info) {
    rs->svc = "cgi";
    CgiVars* cv = malloc(sizeof(CgiVars));
    if (!cv) { json_error(rs, 500, "out of memory"); return; }
    cgi_vars(s, rq, script, info, cv);
    // "NOME=valore" per l'ambiente del processo
    JsonBuf eb = {0};
    size_t* offs = malloc(sizeof(size_t) * (size_t)(cv->n + 1));
    for (int i = 0; offs && i < cv->n; i++) {
        offs[i] = eb.len;
        jb_printf(&eb, "%s=%s", cv->pr[i].name, cv->pr[i].value ? cv->pr[i].value : "");
        jb_raw(&eb, "", 1);
    }
    const char** env = calloc((size_t)cv->n + 1, sizeof(char*));
    if (!offs || !env || eb.oom) {
        free(offs); free(env); free(eb.data); free(cv->names); free(cv);
        json_error(rs, 500, "out of memory");
        return;
    }
    for (int i = 0; i < cv->n; i++) env[i] = eb.data + offs[i];
    char path[4200];
    snprintf(path, sizeof(path), "%s%s", rq->root_abs, script);
    JsonBuf out = {0}, errout = {0};
    char err[300] = "";
    int r = cgi_exec(path, env, rq->body, rq->body_len, s->cfg.timeout_ms, (size_t)256 << 20, &out, &errout, err, sizeof(err));
    free(offs); free(env); free(eb.data); free(cv->names); free(cv);
    if (errout.len && !errout.oom) {
        jb_raw(&errout, "", 1);
        if (!s->cfg.quiet) fprintf(stderr, "[cgi] %s: %s%s", script, errout.data, errout.data[errout.len - 2] == '\n' ? "" : "\n");
    }
    if (r) {
        free(out.data);
        json_error(rs, r, "CGI: %s", err);
        free(errout.data);
        return;
    }
    if (!out.len) { free(out.data); free(errout.data); json_error(rs, 502, "CGI: the program wrote nothing"); return; }
    cgi_response(rs, &out);
    if (errout.len && !errout.oom) one_line(rs->detail, sizeof(rs->detail), errout.data);
    else snprintf(rs->detail, sizeof(rs->detail), "cgi %s", script);
    free(errout.data);
}

// ── siti (virtual host) ─────────────────────────────────────────

// percorso assoluto con "/" come separatore (false se non esiste)
static bool abs_path(const char* in, char* out, size_t n) {
#ifdef _WIN32
    char tmp[4096];
    if (!_fullpath(tmp, in, sizeof(tmp))) return false;
    for (char* q = tmp; *q; q++) if (*q == '\\') *q = '/';
    if (!path_is(tmp, S_IFDIR)) return false;
#else
    char* tmp = realpath(in, NULL);
    if (!tmp) return false;
#endif
    size_t l = strlen(tmp);
    while (l > 1 && tmp[l - 1] == '/') tmp[--l] = '\0';
    bool ok = l < n;
    if (ok) memcpy(out, tmp, l + 1);
#ifndef _WIN32
    free(tmp);
#endif
    return ok;
}

// nome di una cartella usabile come sito: lettere, cifre, '-' e '_' (niente punti: niente "..")
static bool site_label(const char* s, size_t n) {
    if (n == 0 || n > 63) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_') return false;
    return true;
}

static bool has_index(const char* dir) {
    char p[4200];
    snprintf(p, sizeof(p), "%s/index.php", dir);
    if (path_is(p, S_IFREG)) return true;
    snprintf(p, sizeof(p), "%s/index.html", dir);
    return path_is(p, S_IFREG);
}

// radice di un sito automatico: la cartella, o la sua public/ se lei non ha un index (Laravel, Symfony)
static void auto_root(const char* dir, char* out, size_t n) {
    snprintf(out, n, "%.4000s", dir);
    if (has_index(dir)) return;
    char pub[4200];
    snprintf(pub, sizeof(pub), "%.4000s/public", dir);
    if (path_is(pub, S_IFDIR)) snprintf(out, n, "%.4000s", pub);
}

const Site* find_site(SvServer* s, const char* name, size_t n) {
    for (int i = 0; i < s->n_sites; i++)
        if (strlen(s->sites[i].name) == n && !strncmp(s->sites[i].name, name, n)) return &s->sites[i];
    return NULL;
}

// il sito configurato con la cartella più lunga che contiene dir, se no il sito automatico (prima cartella sotto
// static_dir). Chiamata dal thread SMTP: s->sites non cambia dopo l'avvio
bool site_of_dir(SvServer* s, const char* dir, char* out, size_t cap) {
    char d[4200], r[4200];
    if (!abs_path(dir, d, sizeof(d))) return false;
    size_t best = 0;
    for (int i = 0; i < s->n_sites; i++) {
        if (!s->sites[i].dir || !abs_path(s->sites[i].dir, r, sizeof(r))) continue;
        size_t l = strlen(r);
        if (l > best && !strncmp(d, r, l) && (d[l] == '/' || !d[l])) {
            best = l;
            snprintf(out, cap, "%s", s->sites[i].name);
        }
    }
    if (best) return true;
    if (!s->static_dir || s->cfg.no_auto_sites || !abs_path(s->static_dir, r, sizeof(r))) return false;
    size_t l = strlen(r);
    if (strncmp(d, r, l) || d[l] != '/') return false;
    const char* nm = d + l + 1;
    size_t n = strcspn(nm, "/");
    if (!site_label(nm, n)) return false;
    snprintf(out, cap, "%.*s", (int)n, nm);
    return true;
}

static bool use_site(SvServer* s, Request* rq, const char* name, size_t n) {
    const Site* st = find_site(s, name, n);
    char dir[4200];
    if (st && !st->dir) {
        rq->proxy = st;
    } else if (st) {
        snprintf(rq->root_buf, sizeof(rq->root_buf), "%s", st->dir);
    } else if (s->static_dir && !s->cfg.no_auto_sites && site_label(name, n)) {
        snprintf(dir, sizeof(dir), "%s/%.*s", s->static_dir, (int)n, name);
        if (!path_is(dir, S_IFDIR)) return false;
        auto_root(dir, rq->root_buf, sizeof(rq->root_buf));
    } else return false;
    snprintf(rq->site, sizeof(rq->site), "%.*s", (int)n, name);
    if (!rq->proxy) {
        rq->root = rq->root_buf;
        if (!abs_path(rq->root, rq->root_abs, sizeof(rq->root_abs))) snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", rq->root);
    }
    return true;
}

// sito della richiesta dall'Host: "blog.localhost" / "blog.test" / "api.blog.localhost" -> sito "blog",
// un nome completo configurato ("shop.example.com") -> quel sito; altrimenti la cartella del server
void resolve_site(SvServer* s, Request* rq) {
    rq->root = s->static_dir;
    rq->proxy = NULL;
    rq->site[0] = '\0';
    rq->no_site[0] = '\0';
    if (s->doc_root) snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", s->doc_root);
    else if (!s->static_dir || !abs_path(s->static_dir, rq->root_abs, sizeof(rq->root_abs)))
        snprintf(rq->root_abs, sizeof(rq->root_abs), "%s", s->static_dir ? s->static_dir : "");
    char h[256];
    snprintf(h, sizeof(h), "%s", rq->host);
    if (h[0] == '[') return;                                 // indirizzo IPv6
    char* colon = strchr(h, ':');
    if (colon) *colon = '\0';
    size_t l = strlen(h);
    while (l > 0 && h[l - 1] == '.') h[--l] = '\0';          // "blog.localhost."
    for (size_t i = 0; i < l; i++) h[i] = (char)tolower((unsigned char)h[i]);
    if (!l) return;
    if (!strcmp(h, SV_ADMIN_HOST)) { rq->admin_host = true; rq->root = NULL; return; }   // riservato: mai un sito né file
    if (find_site(s, h, l)) { use_site(s, rq, h, l); return; }
    static const char* const SUF[] = { ".localhost", ".test" };
    for (int k = 0; k < 2; k++) {
        size_t sl = strlen(SUF[k]);
        if (l <= sl || strcmp(h + l - sl, SUF[k])) continue;
        size_t bl = l - sl;
        if (use_site(s, rq, h, bl)) return;                  // "api.blog" (un sito con quel nome)
        const char* dot = NULL;                              // sottodominio: si guarda l'ultima etichetta
        for (size_t i = 0; i < bl; i++) if (h[i] == '.') dot = h + i;
        if (dot && use_site(s, rq, dot + 1, (size_t)(h + bl - dot - 1))) return;
        // nessun sito con quel nome: si servono i file della cartella predefinita come prima (un .htaccess che
        // reindirizza www.example.test, un percorso di un sito), ma dove sarebbe comparso il cruscotto (la pagina
        // principale senza index, o nessuna cartella web) una pagina 404 dice che il sito non c'è (no_site_here)
        const char* nm = dot ? dot + 1 : h;
        size_t nl = dot ? (size_t)(h + bl - dot - 1) : bl;
        if ((!s->static_dir || !s->cfg.no_auto_sites) && nl < sizeof(rq->no_site)) { memcpy(rq->no_site, nm, nl); rq->no_site[nl] = '\0'; }
        return;
    }
}

bool client_is_local(const Request* rq) {
    return !rq->tunneled && rq->client && (!strncmp(rq->client, "127.", 4) || !strcmp(rq->client, "::1"));
}
bool admin_moved(SvServer* s, const Request* rq, Response* rs, const char* path);

void html_esc(JsonBuf* b, const char* t) {
    for (; *t; t++) {
        switch (*t) {
        case '<': jb_lit(b, "&lt;"); break;
        case '>': jb_lit(b, "&gt;"); break;
        case '&': jb_lit(b, "&amp;"); break;
        case '"': jb_lit(b, "&quot;"); break;
        case '\'': jb_lit(b, "&#39;"); break;
        default: jb_raw(b, t, 1);
        }
    }
}

// percorso in un URL (%xx per gli spazi e i caratteri speciali, "/" resta)
static void url_esc(JsonBuf* b, const char* t) {
    for (; *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (isalnum(c) || strchr("/-_.~", c)) jb_raw(b, t, 1);
        else jb_printf(b, "%%%02X", c);
    }
}

// CSS delle pagine del server (cruscotto, elenco dei file, errori del proxy): nello stile di Bootstrap 5 (stessi nomi
// di classe: card, badge, table-hover, btn), incorporato e piccolo. Niente CDN: le pagine funzionano offline e non
// fanno richieste fuori dal computer
static const char* const PAGE_CSS =
    ":root{--bg:#f5f6f8;--fg:#212529;--mut:#5c6670;--card:#fff;--line:#dee2e6;--head:#f8f9fa;--acc:#0d6efd;--acc-bg:#e7f1ff;"
    "--ok:#198754;--ok-bg:#d1e7dd;--off:#6c757d;--off-bg:#e9ecef;--bad:#dc3545;--bad-bg:#f8d7da;--code:#f1f3f5;--shadow:0 1px 2px rgba(0,0,0,.05)}"
    "@media(prefers-color-scheme:dark){:root{--bg:#121417;--fg:#dee2e6;--mut:#9aa4ae;--card:#1b1f24;--line:#2f353c;--head:#22272e;--acc:#6ea8fe;"
    "--acc-bg:#1d2a3d;--ok:#75b798;--ok-bg:#13291f;--off:#adb5bd;--off-bg:#2b3035;--bad:#ea868f;--bad-bg:#2c1416;--code:#22272e;--shadow:none}}"
    "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,-apple-system,'Segoe UI',Roboto,"
    "'Helvetica Neue',Arial,sans-serif;-webkit-font-smoothing:antialiased}a{color:var(--acc);text-decoration:none}a:hover{text-decoration:underline}"
    "main,.container{max-width:1240px;margin:0 auto;padding:0 20px}main{padding-top:24px;padding-bottom:40px}"
    "h1{font-size:1.6rem;font-weight:600;margin:0 0 4px}h2{font-size:1.05rem;font-weight:600;margin:32px 0 12px;display:flex;align-items:center;gap:8px}main>h2:first-child{margin-top:0}"
    ".sub{color:var(--mut);margin:0 0 20px}p{margin:0 0 12px}"
    "code,.mono{font:13.5px/1.45 ui-monospace,SFMono-Regular,Menlo,Consolas,'Liberation Mono',monospace}"
    "code{background:var(--code);border-radius:4px;padding:1px 5px;overflow-wrap:anywhere}"
    ".topbar{background:var(--card);border-bottom:1px solid var(--line)}.topbar .container{display:flex;align-items:center;gap:12px;height:56px}"
    ".brand{display:flex;align-items:center;gap:8px;font-weight:700;font-size:1.15rem;color:var(--fg)}.topbar nav{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}"
    ".btn{display:inline-block;font-size:.875rem;line-height:1.5;padding:4px 12px;border-radius:6px;border:1px solid var(--line);color:var(--fg);"
    "background:var(--card);white-space:nowrap}.btn:hover{background:var(--head);text-decoration:none}"
    ".btn-primary{background:var(--acc);border-color:var(--acc);color:#fff}.btn-primary:hover{background:var(--acc);filter:brightness(1.1)}"
    ".badge{display:inline-block;font-size:.75rem;font-weight:600;line-height:1;padding:.35em .65em;border-radius:50rem;white-space:nowrap;"
    "background:var(--off-bg);color:var(--off)}.badge.on{background:var(--ok-bg);color:var(--ok)}.badge.bad{background:var(--bad-bg);color:var(--bad)}"
    ".badge.acc{background:var(--acc-bg);color:var(--acc)}.badge.count{font-weight:500}"
    ".cards{display:grid;grid-template-columns:repeat(auto-fill,minmax(330px,1fr));grid-auto-flow:dense;gap:16px}.card code,.card .mono,.card a.mono{white-space:nowrap}"
    ".card{background:var(--card);border:1px solid var(--line);border-radius:8px;box-shadow:var(--shadow);display:flex;flex-direction:column;min-width:0}"
    ".card-head{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:10px 16px;border-bottom:1px solid var(--line);"
    "background:var(--head);border-radius:8px 8px 0 0;font-weight:600}.card-body{padding:14px 16px;display:flex;flex-direction:column;gap:6px;flex:1}"
    ".card-body .main{font-size:1rem;overflow-wrap:anywhere}.hint{color:var(--mut);font-size:.85rem;overflow-wrap:anywhere}"
    ".card-body .btn{align-self:flex-start;margin-top:auto}"
    ".wrap{overflow-x:auto;background:var(--card);border:1px solid var(--line);border-radius:8px;box-shadow:var(--shadow)}"
    "table{width:100%;border-collapse:separate;border-spacing:0}th,td{text-align:left;padding:10px 16px;border-bottom:1px solid var(--line);vertical-align:middle}"
    "th{font-size:.8rem;font-weight:600;color:var(--mut);text-transform:uppercase;letter-spacing:.04em;background:var(--head)}"
    "tr:last-child td{border-bottom:0}tbody tr:hover td{background:var(--head)}td.n,th.n{text-align:right;white-space:nowrap}td.n{color:var(--mut)}"
    ".site{font-weight:600}.links{display:flex;gap:10px;flex-wrap:wrap;font-size:.85rem}"
    ".path{max-width:420px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;direction:rtl;text-align:left;color:var(--mut)}"
    ".cmd{margin:2px 0 4px;padding:8px 10px;background:var(--code);border-radius:6px;white-space:pre-wrap;overflow-wrap:normal;"
    "font:13px/1.5 ui-monospace,SFMono-Regular,Menlo,Consolas,'Liberation Mono',monospace;color:var(--fg)}"
    "@media(max-width:400px){.cards{grid-template-columns:1fr}.card code{white-space:normal}}"
    ".empty{background:var(--card);border:1px dashed var(--line);border-radius:8px;padding:20px;color:var(--mut)}"
    "footer{color:var(--mut);font-size:.85rem;margin-top:32px}"
    "@media(max-width:640px){.path{max-width:180px}th:nth-child(4),td:nth-child(4){display:none}}";

void page_start(JsonBuf* b, const char* title) {
    jb_lit(b, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<meta name=\"color-scheme\" content=\"light dark\"><link rel=\"icon\" href=\"" APP_ICON_PNG "\"><title>");
    html_esc(b, title);
    jb_lit(b, "</title><style>");
    jb_raw(b, PAGE_CSS, strlen(PAGE_CSS));
    jb_lit(b, "</style></head><body><main>");
}

// che cosa c'è in una cartella di progetto (per il cruscotto)
static const char* project_kind(const char* dir) {
    static const struct { const char* file; const char* kind; } K[] = {
        { "artisan", "Laravel" }, { "wp-load.php", "WordPress" }, { "wp-config.php", "WordPress" }, { "bin/console", "Symfony" },
        { "craft", "Craft CMS" }, { "spark", "CodeIgniter" }, { "core/lib/Drupal.php", "Drupal" }, { "web/core/lib/Drupal.php", "Drupal" },
        { "configuration.php", "Joomla" }, { "composer.json", "PHP" }, { "index.php", "PHP" }, { "public/index.php", "PHP" },
        { "package.json", "Node" }, { "index.html", "Static" },
    };
    char p[4300];
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, K[i].file);
        if (path_is(p, S_IFREG)) return K[i].kind;
    }
    return "Folder";
}

typedef struct { char name[256]; bool dir; long long size, mtime; } DirEnt;

static int dirent_cmp(const void* a, const void* b) {
    const DirEnt* x = a; const DirEnt* y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

// voci di una cartella senza i file nascosti, cartelle prima (NULL se non si apre)
static DirEnt* list_dir(const char* dir, int* count) {
    *count = 0;
    DIR* d = opendir(dir);
    if (!d) return NULL;
    int cap = 64, n = 0;
    DirEnt* v = malloc(sizeof(DirEnt) * (size_t)cap);
    struct dirent* e;
    while (v && (e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(v[0].name)) continue;
        if (n == cap) {
            if (cap >= 100000) break;
            DirEnt* nv = realloc(v, sizeof(DirEnt) * (size_t)cap * 2);
            if (!nv) break;
            v = nv; cap *= 2;
        }
        char p[4400];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        DirEnt* de = &v[n];
        snprintf(de->name, sizeof(de->name), "%s", e->d_name);
        de->dir = path_is(p, S_IFDIR);
        de->size = de->mtime = 0;
        if (!de->dir && !file_info(p, &de->size, &de->mtime)) continue;
        n++;
    }
    closedir(d);
    if (v) qsort(v, (size_t)n, sizeof(DirEnt), dirent_cmp);
    *count = n;
    return v;
}

static void human_size(long long n, char* out, size_t sz) {
    if (n < 1024) snprintf(out, sz, "%lld B", n);
    else if (n < 1024 * 1024) snprintf(out, sz, "%.1f KB", n / 1024.0);
    else if (n < 1024LL * 1024 * 1024) snprintf(out, sz, "%.1f MB", n / 1048576.0);
    else snprintf(out, sz, "%.1f GB", n / 1073741824.0);
}

// elenco dei file di una cartella senza index (--dir-listing)
static void dir_listing(const Request* rq, Response* rs, const char* full) {
    int n;
    DirEnt* v = list_dir(full, &n);
    if (!v) { web_not_found(rq, rs); return; }
    JsonBuf* b = &rs->body;
    char title[2200];
    snprintf(title, sizeof(title), "Index of %s", rq->path);
    page_start(b, title);
    jb_lit(b, "<h1>Index of ");
    html_esc(b, rq->path);
    jb_lit(b, "</h1><p class=\"sub\">");
    html_esc(b, rq->site[0] ? rq->site : "localhost");
    jb_lit(b, "</p><div class=\"wrap\"><table><tr><th>Name</th><th class=\"n\">Size</th><th class=\"n\">Modified</th></tr>");
    if (strcmp(rq->path, "/")) jb_lit(b, "<tr><td><a href=\"../\">../</a></td><td></td><td></td></tr>");
    for (int i = 0; i < n; i++) {
        jb_lit(b, "<tr><td><a href=\"");
        url_esc(b, v[i].name);
        if (v[i].dir) jb_lit(b, "/");
        jb_lit(b, "\">");
        html_esc(b, v[i].name);
        if (v[i].dir) jb_lit(b, "/");
        jb_lit(b, "</a></td><td class=\"n\">");
        if (!v[i].dir) {
            char hs[32], when[32];
            human_size(v[i].size, hs, sizeof(hs));
            time_t t = (time_t)v[i].mtime;
            struct tm tmv;
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tmv);
            jb_printf(b, "%s</td><td class=\"n\">%s", hs, when);
        } else jb_lit(b, "</td><td class=\"n\">");
        jb_lit(b, "</td></tr>");
    }
    jb_lit(b, "</table></div></main></body></html>");
    free(v);
    rs->status = 200;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
}

void php_site_version(SvServer* s, const char* name, const char* root, char* out, size_t n);
bool php_installed(SvServer* s, const char* ver);
// riga di un sito nel cruscotto: indirizzo (anche HTTPS), tipo di progetto, versione di PHP (P4.7), cartella
static void dash_site_row(SvServer* s, JsonBuf* b, const char* name, const char* kind, const char* where, bool link,
                          const char* php, bool php_ok, const char* php_def) {
    jb_lit(b, "<tr><td>");
    if (link) {
        jb_lit(b, "<a class=\"site\" href=\"http://");
        html_esc(b, name);
        jb_printf(b, ".localhost:%d/\">", s->port);
        html_esc(b, name);
        jb_lit(b, ".localhost</a>");
        jb_printf(b, "<div class=\"links\"><span class=\"hint\">:%d</span>", s->port);
        if (s->https_fd != BAD_SOCK) {
            jb_lit(b, "<a href=\"https://");
            html_esc(b, name);
            jb_printf(b, ".localhost:%d/\">https</a>", s->https_port);
        }
        jb_lit(b, "</div>");
    } else { jb_lit(b, "<span class=\"site\">"); html_esc(b, name); jb_lit(b, "</span>"); }
    bool plain = !strcmp(kind, "Static") || !strcmp(kind, "Proxy") || !strcmp(kind, "Node");
    jb_printf(b, "</td><td><span class=\"badge%s\">", plain ? "" : " acc");
    html_esc(b, kind);
    jb_lit(b, "</span></td><td>");
    if (php && php[0]) {
        jb_printf(b, "<span class=\"badge%s\" title=\"%s\">", php_ok ? " on" : " bad",
                  php_ok ? "from the site setting or its .php-version file" : "not installed: the default PHP answers");
        html_esc(b, php);
        if (php_ok) jb_lit(b, "</span>"); else jb_lit(b, " missing</span>");
    } else if (php_def) {
        jb_lit(b, "<span class=\"hint\">default");
        if (php_def[0]) { jb_lit(b, " ("); html_esc(b, php_def); jb_lit(b, ")"); }
        jb_lit(b, "</span>");
    } else jb_lit(b, "<span class=\"hint\">&mdash;</span>");
    jb_lit(b, "</td><td><div class=\"path mono\" title=\"");
    html_esc(b, where);
    jb_lit(b, "\">&lrm;");
    html_esc(b, where);
    jb_lit(b, "&lrm;</div></td></tr>");
}

// scheda di un servizio: titolo, stato, valore principale (HTML già pronto), suggerimento, pulsante facoltativo
static void dash_card_cls(JsonBuf* b, const char* cls, const char* title, bool on, const char* main_html, const char* hint_html,
                          const char* btn_href, const char* btn_text) {
    jb_printf(b, "<div class=\"card%s%s\"><div class=\"card-head\"><span>", cls ? " " : "", cls ? cls : "");
    html_esc(b, title);
    jb_printf(b, "</span><span class=\"badge%s\">%s</span></div><div class=\"card-body\"><div class=\"main\">%s</div>",
              on ? " on" : "", on ? "running" : "off", main_html);
    if (hint_html && hint_html[0]) jb_printf(b, "<div class=\"hint\">%s</div>", hint_html);
    if (btn_href) jb_printf(b, "<a class=\"btn\" href=\"%s\">%s</a>", btn_href, btn_text);
    jb_lit(b, "</div></div>");
}
static void dash_card(JsonBuf* b, const char* title, bool on, const char* main_html, const char* hint_html,
                      const char* btn_href, const char* btn_text) {
    dash_card_cls(b, NULL, title, on, main_html, hint_html, btn_href, btn_text);
}

// versione della predefinita chiesta a php-cgi stesso ("PHP 8.5.13 (cgi-fcgi) ..."), quando il percorso non la dice
// (/usr/bin/php-cgi, php/php-cgi.exe). Una volta, per il cruscotto; senza shell né input di altri (il percorso è della
// configurazione), errori scartati
static void php_probe_version(SvServer* s) {
#ifndef _WIN32
    mx_lock(&s->svc_mx);
    bool need = !s->php_ver[0] && s->php_cgi_path && !s->php_fcgi_addr && !s->php_probed;
    s->php_probed = true;
    char path[1024];
    snprintf(path, sizeof(path), "%s", s->php_cgi_path ? s->php_cgi_path : "");
    mx_unlock(&s->svc_mx);
    if (!need || strchr(path, '\'')) return;
    char cmd[1200], line[256] = "";
    snprintf(cmd, sizeof(cmd), "'%s' -n -v 2>/dev/null", path);
    FILE* f = popen(cmd, "r");
    if (!f) return;
    if (!fgets(line, sizeof(line), f)) line[0] = '\0';
    pclose(f);
    char v[24];
    if (strncmp(line, "PHP ", 4) || !fcgi_version_match(line + 4, line + 4)) return;
    size_t k = 0;
    while (k + 1 < sizeof(v) && (isdigit((unsigned char)line[4 + k]) || line[4 + k] == '.')) { v[k] = line[4 + k]; k++; }
    v[k] = '\0';
    mx_lock(&s->svc_mx);
    if (!s->php_ver[0]) snprintf(s->php_ver, sizeof(s->php_ver), "%s", v);
    mx_unlock(&s->svc_mx);
#else
    (void)s;
#endif
}

void dashboard(SvServer* s, Response* rs) {
    JsonBuf* b = &rs->body;
    php_probe_version(s);
    // stato dei servizi (i socket in ascolto dicono se un servizio è acceso: il contesto TLS esiste anche per MySQL)
    bool web_https = s->https_fd != BAD_SOCK, mysql_on = s->mysql_fd != BAD_SOCK, mail_on = s->mail_fd != BAD_SOCK && s->mail;
    char php_desc[400] = "", php_ver[24] = "", vers_html[1200] = "";
    bool php_on;
    mx_lock(&s->svc_mx);                                  // (i pool di PHP cambiano con sv_server_service)
    php_on = s->php != NULL;
    if (php_on) snprintf(php_desc, sizeof(php_desc), "%s", fcgi_pool_describe(s->php));
    snprintf(php_ver, sizeof(php_ver), "%s", s->php_ver);
    size_t vl = 0;
    for (int i = 0; i < s->npv && vl + 120 < sizeof(vers_html); i++)
        vl += (size_t)snprintf(vers_html + vl, sizeof(vers_html) - vl, "%s<span class=\"badge%s\" title=\"%s\">%s%s</span>",
                               i ? " " : "", s->pv[i].pool ? " on" : s->pv[i].failed ? " bad" : "",
                               s->pv[i].pool ? "running" : s->pv[i].failed ? "failed to start" : "starts with the first request",
                               s->pv[i].ver, s->pv[i].failed ? " failed" : "");
    mx_unlock(&s->svc_mx);

    jb_lit(b, "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<meta name=\"color-scheme\" content=\"light dark\"><link rel=\"icon\" href=\"" APP_ICON_PNG "\"><title>SegVault</title><style>");
    jb_raw(b, PAGE_CSS, strlen(PAGE_CSS));
    jb_lit(b, "</style></head><body><header class=\"topbar\"><div class=\"container\"><span class=\"brand\"><img src=\"" APP_ICON_PNG "\" alt=\"\" width=\"24\" height=\"24\">SegVault</span>"
              "<span class=\"badge\">" SV_VERSION_STR "</span><nav>");
    if (mail_on) jb_lit(b, "<a class=\"btn\" href=\"/.segvault/mail/\">Mail</a>");
    jb_lit(b, "<a class=\"btn\" href=\"/.segvault/\">Sites</a></nav></div></header><main>");

    // servizi
    jb_lit(b, "<h2>Services</h2><div class=\"cards\">");
    char m[1600], h[1600];
    snprintf(m, sizeof(m), "<a class=\"mono\" href=\"http://localhost:%d/\">http://localhost:%d</a>", s->port, s->port);
    JsonBuf hb = {0};
    if (s->static_dir && !s->cfg.no_auto_sites)
        jb_printf(&hb, "Every folder of the web folder is a site at <code>NAME.localhost:%d</code>", s->port);
    else jb_lit(&hb, "Static files and PHP of the web folder");
    if (s->static_dir) {                                  // (percorso lungo: la fine, intero al passaggio del mouse)
        jb_lit(&hb, "<div class=\"path mono\" title=\"");
        html_esc(&hb, s->static_dir);
        jb_lit(&hb, "\">&lrm;");
        html_esc(&hb, s->static_dir);
        jb_lit(&hb, "&lrm;</div>");
    }
    jb_raw(&hb, "", 1);
    dash_card(b, "Web", true, m, hb.data ? hb.data : "", NULL, NULL);
    free(hb.data);

    if (php_on) {
        JsonBuf pm = {0};
        if (php_ver[0]) { jb_lit(&pm, "PHP "); html_esc(&pm, php_ver); }
        else jb_lit(&pm, "PHP");
        jb_lit(&pm, " <span class=\"hint\">default</span>");
        if (vers_html[0]) { jb_lit(&pm, "<div class=\"links\" style=\"margin-top:6px\">"); jb_raw(&pm, vers_html, strlen(vers_html)); jb_lit(&pm, "</div>"); }
        jb_raw(&pm, "", 1);
        JsonBuf ph = {0};
        html_esc(&ph, php_desc);
        if (vers_html[0]) jb_lit(&ph, ". A site picks its version in a <code>.php-version</code> file");
        jb_raw(&ph, "", 1);
        dash_card(b, "PHP", true, pm.data ? pm.data : "PHP", ph.data ? ph.data : "", NULL, NULL);
        free(pm.data); free(ph.data);
    } else dash_card(b, "PHP", false, "Off", s->php_cgi_path || s->php_fcgi_addr ? "Turn it on from the app" : "Start with <code>--php auto</code>", NULL, NULL);

    if (mysql_on) {
        snprintf(m, sizeof(m), "<span class=\"mono\">127.0.0.1:%d</span>", s->mysql_port);
        snprintf(h, sizeof(h), "<pre class=\"cmd\">mysql -h 127.0.0.1 -P %d -u root -p</pre>", s->mysql_port);
        dash_card(b, "MySQL protocol", true, m, h, NULL, NULL);
    } else dash_card(b, "MySQL protocol", false, "Off", "Start with <code>--mysql-port 3306</code>", NULL, NULL);

    if (web_https) {
        // /.segvault/https: queste pagine su HTTPS, già con l'accesso (il cookie http là non vale)
        snprintf(m, sizeof(m), "<a class=\"mono\" href=\"/.segvault/https\" title=\"Open these admin pages over HTTPS (signs you in there)\">"
                 "https://localhost:%d</a>", s->https_port);
        JsonBuf th = {0};
        if (h2_enabled()) jb_lit(&th, "HTTP/2 &middot; ");
        html_esc(&th, tls_library(s->tls));
        jb_lit(&th, "<div class=\"path mono\" title=\"");
        html_esc(&th, tls_ca_path(s->tls));
        jb_lit(&th, "\">&lrm;CA ");
        html_esc(&th, tls_ca_path(s->tls));
        jb_lit(&th, "&lrm;</div>");
        jb_raw(&th, "", 1);
        dash_card(b, "HTTPS", true, m, th.data ? th.data : "", NULL, NULL);
        free(th.data);
    } else dash_card(b, "HTTPS", false, "Off", "Start with <code>--https-port 8443</code>", NULL, NULL);

    if (mail_on) {
        int n = mail_count(s->mail);
        snprintf(m, sizeof(m), "%d message%s caught", n, n == 1 ? "" : "s");
        snprintf(h, sizeof(h), "SMTP <span class=\"mono\">127.0.0.1:%d</span>; PHP <code>mail()</code> lands here", s->mail_port);
        dash_card(b, "Mail catcher", true, m, h, "/.segvault/mail/", "Open inbox");
    } else dash_card(b, "Mail catcher", false, "Off", "Start with <code>--mail-port 1025</code>", NULL, NULL);

    // l'API HTTP è per i programmi (script, app, frontend JavaScript), non una pagina: niente link (dal browser
    // risponderebbe col JSON dell'errore di autenticazione), un esempio da copiare
    if (s->api[0]) {
        JsonBuf am = {0}, ah = {0};
        jb_lit(&am, "SQL over HTTP, for programs <span class=\"hint\">(not a page)</span>");
        jb_raw(&am, "", 1);
        bool auth = s->token || s->root_pw || s->cfg.require_login;
        jb_printf(&ah, "<pre class=\"cmd\">curl http://127.0.0.1:%d", s->port);
        html_esc(&ah, s->api);
        jb_printf(&ah, "/query -H 'Content-Type: application/json' %s-d '{\"sql\":\"SELECT 1\"}'</pre>",
                  auth ? "-H 'Authorization: Bearer TOKEN' " : "");
        if (s->cfg.require_login) jb_lit(&ah, "With users: <code>-u user:password</code> instead of the token");
        else if (s->token) jb_lit(&ah, "TOKEN: the token the server was started with");
        else if (s->root_pw) jb_lit(&ah, "TOKEN: the root password (file <code>root-password</code> of the data folder); "
                                         "not needed by programs of your own OS user");
        jb_lit(&ah, "<br>Reference: <code>docs/API.md</code>");   // (nella cartella del progetto)
        jb_raw(&ah, "", 1);
        dash_card_cls(b, NULL, "HTTP API", true, am.data ? am.data : "", ah.data ? ah.data : "", NULL, NULL);
        free(am.data); free(ah.data);
    }
    jb_lit(b, "</div>");

    // siti
    int shown = 0;
    JsonBuf rows = {0};
    char pv[24];
    for (int i = 0; i < s->n_sites; i++) {
        const Site* st = &s->sites[i];
        char where[600];
        if (st->dir) snprintf(where, sizeof(where), "%s", st->dir);
        else snprintf(where, sizeof(where), "proxy \xe2\x86\x92 http://%s:%d", st->phost, st->pport);
        bool full = strchr(st->name, '.') != NULL;
        if (st->dir) php_site_version(s, st->name, st->dir, pv, sizeof(pv));
        dash_site_row(s, &rows, st->name, st->dir ? project_kind(st->dir) : "Proxy", where, !full,
                      st->dir ? pv : NULL, st->dir && php_installed(s, pv), st->dir && php_on ? php_ver : NULL);
        shown++;
    }
    if (s->static_dir && !s->cfg.no_auto_sites) {
        int n;
        DirEnt* v = list_dir(s->static_dir, &n);
        for (int i = 0; v && i < n; i++) {
            if (!v[i].dir || !site_label(v[i].name, strlen(v[i].name)) || find_site(s, v[i].name, strlen(v[i].name))) continue;
            char dir[4400], root[4400];
            snprintf(dir, sizeof(dir), "%s/%s", s->static_dir, v[i].name);
            auto_root(dir, root, sizeof(root));
            php_site_version(s, NULL, root, pv, sizeof(pv));
            dash_site_row(s, &rows, v[i].name, project_kind(dir), root, true, pv, php_installed(s, pv), php_on ? php_ver : NULL);
            shown++;
        }
        free(v);
    }
    jb_printf(b, "<h2>Sites <span class=\"badge count\">%d</span></h2>", shown);
    if (shown) {
        jb_lit(b, "<div class=\"wrap\"><table class=\"table-hover\"><thead><tr><th>Site</th><th>Type</th><th>PHP</th><th>Root</th></tr></thead><tbody>");
        if (rows.data) jb_raw(b, rows.data, rows.len);
        jb_lit(b, "</tbody></table></div>");
    } else {
        jb_lit(b, "<div class=\"empty\">No sites yet. Every folder in the web folder");
        if (s->static_dir) { jb_lit(b, " (<code>"); html_esc(b, s->static_dir); jb_lit(b, "</code>)"); }
        jb_lit(b, " becomes <code>http://NAME.localhost</code>; a dev server becomes a site with <code>--site NAME=http://127.0.0.1:5173</code>.</div>");
    }
    free(rows.data);
    jb_lit(b, "<footer>SegVault " SV_VERSION_STR " &middot; this page is visible only from this computer</footer></main></body></html>");
    rs->status = 200;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
}

// Windows apre lo stesso file con nomi diversi: "a.php." e "a.php " (punti e spazi finali tolti),
// "HTACCE~1" (nome corto 8.3 di .htaccess), caratteri jolly. Un segmento così non è mai valido: altrimenti
// /wp-config.php. non sarebbe PHP per il router ma aprirebbe wp-config.php, e /ENV~1 aprirebbe .env
static bool win_alias_segment(const char* p) {
#ifdef _WIN32
    const bool win = true;
#else
    const bool win = false;
#endif
    for (const char* q = p; *q; ) {
        while (*q == '/') q++;
        const char* e = q;
        while (*e && *e != '/') e++;
        if (e > q) {
            char last = e[-1];
            if (win && (last == '.' || last == ' ')) return true;
            for (const char* c = q; c < e; c++) {
                if (win && (*c == '<' || *c == '>' || *c == '|' || *c == '"' || *c == '*' || *c == '?')) return true;
                if (win && *c == '~' && c + 1 < e && c[1] >= '0' && c[1] <= '9') return true;
            }
        }
        q = e;
    }
    return false;
}

// file che non si mostrano mai come testo (sorgenti eseguibili da PHP o inclusi, segreti)
static bool never_serve(const char* p) {
    const char* slash = strrchr(p, '/');
    const char* name = slash ? slash + 1 : p;
    const char* dot = strrchr(name, '.');
    if (!dot) return false;
    static const char* const EXT[] = { ".phtml", ".phar", ".php3", ".php4", ".php5", ".php7", ".php8", ".phps", ".inc" };
    for (size_t i = 0; i < sizeof(EXT) / sizeof(EXT[0]); i++) if (!strcasecmp(dot, EXT[i])) return true;
    return false;
}

// file del formato SegVault (dati, catalogo, utenti con gli hash delle password, log): mai serviti, anche se un
// BACKUP TO li ha messi dentro la cartella di un sito (CR-B6)
static bool segvault_data_file(const char* path) {
    const char* b = strrchr(path, '/');
    b = b ? b + 1 : path;
    static const char* const F[] = { "segvault.db", "segvault.cat", "segvault.free", "segvault.wal", "users.dat", "sequences.txt" };
    for (size_t i = 0; i < sizeof(F) / sizeof(F[0]); i++) {
        size_t l = strlen(F[i]);
        // anche "users.dat." / "users.dat::$DATA" e simili alias di Windows
        if (!strncasecmp(b, F[i], l) && (b[l] == '\0' || b[l] == '.' || b[l] == ':' || b[l] == ' ')) return true;
    }
    return false;
}

// sito web (static_dir): file statici, script .php, cartelle con index.php / index.html,
// e il "front controller" (un percorso che non esiste va a /index.php: URL di WordPress e Laravel)
bool no_site_here(const Request* rq) {
    return rq->no_site[0] && !rq->proxy && !strcmp(rq->path, "/") && (!rq->root || !has_index(rq->root));
}
void no_site_page(SvServer* s, Request* rq, Response* rs) {
    JsonBuf* b = &rs->body;
    page_start(b, "No such site");
    jb_lit(b, "<h1>No site called &ldquo;");
    html_esc(b, rq->no_site);
    jb_lit(b, "&rdquo;</h1>");
    if (client_is_local(rq)) {                            // (i percorsi del computer solo a chi è su questo computer)
        if (s->static_dir && !s->cfg.no_auto_sites) {
            jb_lit(b, "<p class=\"sub\">Every folder of the web folder is a site. Create the folder <code>");
            html_esc(b, s->static_dir);
            jb_lit(b, "/");
            html_esc(b, rq->no_site);
            jb_lit(b, "</code> and reload this page.</p>");
        } else if (!s->static_dir)
            jb_lit(b, "<p class=\"sub\">This server has no web folder yet: choose one in the app (Server &rsaquo; Web folder) or start "
                      "<code>segvault-server</code> with <code>--static DIR</code>. Every folder inside it becomes a site.</p>");
        else jb_lit(b, "<p class=\"sub\">Sites from folders are turned off (<code>--no-auto-sites</code>); add it with <code>--site NAME=DIR</code>.</p>");
        jb_printf(b, "<p><a class=\"btn\" href=\"http://localhost:%d/\">All sites</a></p>", s->port);
    } else jb_lit(b, "<p class=\"sub\">This server has no site with that name.</p>");
    jb_lit(b, "</main></body></html>");
    rs->status = 404;
    rs->content_type = "text/html; charset=utf-8";
    rs->extra_headers = "Cache-Control: no-store\r\n";
    snprintf(rs->detail, sizeof(rs->detail), "no site %.100s", rq->no_site);
}

void proj_procs(SvServer* s, const char* root);
void handle_web(SvServer* s, Request* rq, Response* rs) {
    proj_procs(s, rq->root);                              // P4.10: i processi del progetto, alla prima richiesta
    if (no_site_here(rq)) { no_site_page(s, rq, rs); return; }
    const char* p = rq->path;
    // niente "..", backslash o percorsi nascosti: si resta dentro static_dir
    for (const char* q = p; *q; q++) {
        if (*q == '\\' || *q == ':') { web_not_found(rq, rs); return; }
        // file nascosti e ".." no; /.well-known/ sì (certificati ACME, security.txt, ...)
        if (*q == '/' && q[1] == '.' && !(q == p && !strncmp(q, "/.well-known/", 13))) { web_not_found(rq, rs); return; }
    }
    if (win_alias_segment(p)) { web_not_found(rq, rs); return; }
    if (segvault_data_file(p)) { web_not_found(rq, rs); return; }
    // .htaccess del sito (mod_rewrite, Require all denied, Options -Indexes), come Apache
    if (!rq->rw_done && !s->cfg.no_htaccess) {
        rq->rw_done = true;
        RwRequest rr = { rq->root, rq->path, rq->query, rq->method, rq->host, rq->headers, rq->client, NULL,
                         rq->https ? rq->https_port : s->port, rq->https };
        char the_request[8300];
        snprintf(the_request, sizeof(the_request), "%s %s HTTP/1.%d", rq->method, rq->uri, rq->http10 ? 0 : 1);
        rr.the_request = the_request;
        RwResult* rw = malloc(sizeof(RwResult));
        if (!rw) { json_error(rs, 500, "out of memory"); return; }
        rw_apply(&rr, rw);
        if (rw->error[0] && !s->cfg.quiet) fprintf(stderr, "[htaccess] %s\n", rw->error);
        rq->no_listing = rw->no_listing;
        if (rw->action == RW_TOO_LONG || (rw->action == RW_REWRITE && (strlen(rw->path) >= sizeof(rq->path) ||
                                                                       strlen(rw->query) >= sizeof(rq->query)))) {
            free(rw);                                  // una regola produrrebbe un indirizzo troppo lungo: 414, non troncato
            json_error(rs, 414, "request target too long after the .htaccess rewrite");
            return;
        }
        if (rw->action == RW_FORBIDDEN || rw->action == RW_GONE) {
            int st = rw->action == RW_FORBIDDEN ? 403 : 410;
            free(rw);
            json_error(rs, st, st == 403 ? "forbidden (.htaccess)" : "gone");
            return;
        }
        if (rw->action == RW_REDIRECT) {
            size_t ll = strlen(rw->location);
            bool bad = false;
            for (size_t i = 0; i < ll; i++) if (rw->location[i] == '\r' || rw->location[i] == '\n') bad = true;
            if (!bad) {
                rs->own_headers = malloc(ll + 32);
                if (rs->own_headers) {
                    sprintf(rs->own_headers, "Location: %s\r\n", rw->location);
                    rs->extra_headers = rs->own_headers;
                }
            }
            rs->status = rw->status;
            rs->content_type = "text/plain; charset=utf-8";
            jb_lit(&rs->body, "redirect\n");
            snprintf(rs->detail, sizeof(rs->detail), "htaccess -> %.100s", rw->location);
            free(rw);
            return;
        }
        if (rw->action == RW_REWRITE) {               // si ricomincia con il nuovo percorso (controlli compresi)
            if (rw->path[0] != '/') { free(rw); web_not_found(rq, rs); return; }
            snprintf(rq->path, sizeof(rq->path), "%s", rw->path);
            snprintf(rq->query, sizeof(rq->query), "%s", rw->query);
            free(rw);
            handle_web(s, rq, rs);
            return;
        }
        free(rw);
    }
    bool get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    char script[2048] = "", info[2048] = "", full[4096];

    // /a/b.php o /a/b.php/resto (PATH_INFO)
    for (const char* q = p; (q = ci_strstr(q, ".php")); q += 4)
        if (q[4] == '\0' || q[4] == '/') {
            snprintf(script, sizeof(script), "%.*s", (int)(q + 4 - p), p);
            snprintf(info, sizeof(info), "%s", q + 4);
            break;
        }
    // programmi CGI (--cgi): /cgi-bin/a.pl, /x.py/resto (PATH_INFO); solo file che esistono
    bool cgi = false;
    if (!script[0] && s->cfg.cgi) {
        size_t pl = strlen(p);
        for (size_t i = 1; i <= pl && !cgi; i++) {
            if (i < pl && p[i] != '/') continue;
            if (!cgi_is_script(p, i)) continue;
            int n = snprintf(full, sizeof(full), "%s%.*s", rq->root, (int)i, p);
            if (n < 0 || (size_t)n >= sizeof(full) || !path_is(full, S_IFREG)) continue;
            snprintf(script, sizeof(script), "%.*s", (int)i, p);
            snprintf(info, sizeof(info), "%s", p + i);
            cgi = true;
        }
    }
    if (!script[0]) {
        int n = snprintf(full, sizeof(full), "%s%s", rq->root, p);
        if (n < 0 || (size_t)n >= sizeof(full) - 16) { web_not_found(rq, rs); return; }
        if (path_is(full, S_IFDIR)) {
            size_t pl = strlen(p);
            if (pl == 0 || p[pl - 1] != '/') {             // /cartella -> /cartella/ (i link relativi funzionano)
                const char* qm = strchr(rq->uri, '?');
                size_t ul = qm ? (size_t)(qm - rq->uri) : strlen(rq->uri);
                rs->own_headers = malloc(ul + strlen(rq->uri) + 32);
                if (!rs->own_headers) { json_error(rs, 500, "out of memory"); return; }
                sprintf(rs->own_headers, "Location: %.*s/%s\r\n", (int)ul, rq->uri, qm ? qm : "");
                rs->extra_headers = rs->own_headers;
                rs->status = 301;
                rs->content_type = "text/plain; charset=utf-8";
                jb_lit(&rs->body, "moved\n");
                return;
            }
            char idx[4096 + 16];
            snprintf(idx, sizeof(idx), "%sindex.php", full);
            if (path_is(idx, S_IFREG)) snprintf(script, sizeof(script), "%sindex.php", p);
            else {
                snprintf(idx, sizeof(idx), "%sindex.html", full);
                if (!path_is(idx, S_IFREG)) {
                    if (!get) { web_not_found(rq, rs); return; }
                    if (!strcmp(p, "/") && admin_moved(s, rq, rs, "/.segvault/")) {}   // il cruscotto sta altrove
                    else if (s->cfg.dir_listing && !rq->no_listing) dir_listing(rq, rs, full);
                    else web_not_found(rq, rs);
                    return;
                }
                strcat(full, "index.html");
            }
        } else if (!path_is(full, S_IFREG)) {
            char idx[4096];
            snprintf(idx, sizeof(idx), "%s/index.php", rq->root);
            if (s->php && path_is(idx, S_IFREG)) snprintf(script, sizeof(script), "/index.php");
            else { web_not_found(rq, rs); return; }
        }
    }
    if (cgi) { run_cgi(s, rq, rs, script, info); return; }
    // senza --cgi il sorgente di un programma CGI non si mostra (come per PHP): .cgi e .pl ovunque, .py e .rb in /cgi-bin/
    if (!s->cfg.cgi) {
        size_t pl = strlen(p);
        bool in_bin = !strncmp(p, "/cgi-bin/", 9);
        if (pl > 4 && (!strcasecmp(p + pl - 4, ".cgi") || !strcasecmp(p + pl - 3, ".pl") ||
                       (in_bin && (!strcasecmp(p + pl - 3, ".py") || !strcasecmp(p + pl - 3, ".rb"))))) {
            json_error(rs, 403, "CGI programs are not enabled on this server (start it with --cgi)");
            return;
        }
    }
    if (script[0]) {
        if (!s->php) {                    // il codice sorgente (con le password del database) non si mostra mai
            json_error(rs, 403, "PHP is not enabled on this server (start it with --php)");
            return;
        }
        snprintf(full, sizeof(full), "%s%s", rq->root, script);
        if (!path_is(full, S_IFREG)) { web_not_found(rq, rs); return; }
        run_php(s, rq, rs, script, info);
        return;
    }
    if (!get) {
        rs->extra_headers = "Allow: GET, HEAD\r\n";
        json_error(rs, 405, "use GET");
        return;
    }
    if (never_serve(full)) { json_error(rs, 403, "this file type is never served as text"); return; }
    serve_file(s, rq, rs, full);
}

