/*
SCOPO: cattura delle email di sviluppo (vedi mail.h).
       - server SMTP minimo (EHLO, AUTH accettato con qualsiasi credenziale, MAIL, RCPT, DATA, RSET,
         NOOP, QUIT): ogni messaggio diventa DIR/ID.eml, con le intestazioni Return-Path e
         X-SegVault-Rcpt (i destinatari della busta: anche i Bcc);
       - lettura dei messaggi: intestazioni con le parole codificate (RFC 2047), parti MIME
         (multipart annidati, base64, quoted-printable, ISO-8859-1 -> UTF-8), allegati;
       - pagina web e API JSON sotto /.segvault/mail;
       - client "sendmail" per mail() di PHP;
       - inoltro di un messaggio a un server SMTP vero (P4.14: STARTTLS o TLS, AUTH PLAIN / LOGIN).
*/
#include "common.h"
#include "mail.h"
#include "h2.h"     // sv_poll
#include "tls.h"    // tls_connect (inoltro)
#include "app_icon_png.h"   // tools/app_icon.sh

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <direct.h>
  #include <io.h>
  #include <fcntl.h>
  #define BAD_SOCK INVALID_SOCKET
  #define sock_close closesocket
  #define SEND_FLAGS 0
  typedef CRITICAL_SECTION ml_mutex;
  static void mx_init(ml_mutex* m)    { InitializeCriticalSection(m); }
  static void mx_lock(ml_mutex* m)    { EnterCriticalSection(m); }
  static void mx_unlock(ml_mutex* m)  { LeaveCriticalSection(m); }
  static void mx_destroy(ml_mutex* m) { DeleteCriticalSection(m); }
  static double ml_now(void) { return (double)GetTickCount64(); }
  #define mkdir_p(d) _mkdir(d)
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <pthread.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
  #define BAD_SOCK (-1)
  #define sock_close close
  #define SEND_FLAGS MSG_NOSIGNAL
  typedef pthread_mutex_t ml_mutex;
  static void mx_init(ml_mutex* m)    { pthread_mutex_init(m, NULL); }
  static void mx_lock(ml_mutex* m)    { pthread_mutex_lock(m); }
  static void mx_unlock(ml_mutex* m)  { pthread_mutex_unlock(m); }
  static void mx_destroy(ml_mutex* m) { pthread_mutex_destroy(m); }
  static double ml_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }
  #define mkdir_p(d) mkdir(d, 0755)
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0                  // Windows / macOS: nessun flag (Windows non eredita i socket: P2.10)
#endif

#define MAIL_MAX_SIZE   (32u << 20)      // un messaggio (con gli allegati)
#define MAIL_MAX_KEEP   2000             // messaggi tenuti: oltre, si cancellano i più vecchi
#define MAIL_MAX_BYTES  (512LL << 20)    // e spazio occupato (P4.14): oltre, idem (l'ultimo arrivato resta sempre)
#define SMTP_IDLE_MS    (120 * 1000)
#define MAX_RCPT        200

typedef struct {
    long      id;
    long long when;                      // ora di arrivo (secondi Unix)
    long long size;
    char      from[256];
    char      to[512];                   // destinatari della busta, separati da ", "
    char      subject[512];
    char      site[64];                  // casella del sito (X-SegVault-Site, P4.14); "" = nessuna
} MailEnt;

struct MailStore {
    char*    dir;
    ml_mutex mx;
    MailEnt* v;                          // dal più vecchio
    int      n, cap;
    long     next_id;
    MailNotify notify;
    void*    notify_ud;
    MailSiteOf site_of;                  // cartella dello script PHP -> sito (mail_set_site_of)
    void*    site_ud;
    atomic_long seq;                     // cresce a ogni messaggio salvato o cancellato (flusso di eventi, P4.14)
    int       max_keep;                  // limiti della conservazione (mail_set_limits)
    long long max_bytes;
    long long total;                     // byte dei messaggi tenuti
    // inoltro a un server SMTP vero (mail_set_relay); mode 0 = spento
    int       relay_mode;                // RELAY_*
    char      relay_host[256];
    int       relay_port;
    char      relay_user[256], relay_pass[256];
    char*     relay_ca;
};
enum { RELAY_OFF, RELAY_STARTTLS, RELAY_TLS, RELAY_PLAIN };

long mail_seq(MailStore* m) { return atomic_load(&m->seq); }

void mail_set_notify(MailStore* m, MailNotify fn, void* ud) { m->notify = fn; m->notify_ud = ud; }
void mail_set_site_of(MailStore* m, MailSiteOf fn, void* ud) { m->site_of = fn; m->site_ud = ud; }

// nome di una casella: lettere, cifre, . _ - (in minuscolo, al massimo 63); "" se non ne resta nulla
static void site_clean(char* out, size_t cap, const char* in, size_t n) {
    size_t j = 0;
    for (size_t i = 0; i < n && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-') out[j++] = (char)tolower(c);
    }
    out[j] = '\0';
}

// ── testo: decodifiche ──────────────────────────────────────────

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static void b64_decode_to(JsonBuf* o, const char* s, size_t n) {
    unsigned acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        int v = b64val((unsigned char)s[i]);
        if (v < 0) { if (s[i] == '=') break; continue; }   // spazi e a capo ignorati
        acc = (acc << 6 | (unsigned)v) & 0xFFFFFFu;
        bits += 6;
        if (bits >= 8) { bits -= 8; char c = (char)((acc >> bits) & 0xFF); jb_raw(o, &c, 1); }
    }
}

static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// quoted-printable; header: "_" vale uno spazio (parole codificate Q)
static void qp_decode_to(JsonBuf* o, const char* s, size_t n, bool header) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '=' && i + 1 < n && (s[i + 1] == '\r' || s[i + 1] == '\n')) {   // a capo morbido
            i++;
            if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') i++;
            continue;
        }
        if (c == '=' && i + 2 < n && hexv((unsigned char)s[i + 1]) >= 0 && hexv((unsigned char)s[i + 2]) >= 0) {
            char d = (char)(hexv((unsigned char)s[i + 1]) * 16 + hexv((unsigned char)s[i + 2]));
            jb_raw(o, &d, 1);
            i += 2;
            continue;
        }
        if (header && c == '_') c = ' ';
        jb_raw(o, &c, 1);
    }
}

static bool latin_charset(const char* cs) {
    return !strcasecmp(cs, "iso-8859-1") || !strcasecmp(cs, "latin1") || !strcasecmp(cs, "iso-8859-15") ||
           !strcasecmp(cs, "windows-1252") || !strcasecmp(cs, "cp1252") || !strcasecmp(cs, "us-ascii");
}

// testo nel charset cs -> UTF-8 (i charset latini vengono convertiti, gli altri lasciati così)
static void to_utf8(JsonBuf* o, const char* s, size_t n, const char* cs) {
    if (!cs || !*cs || !latin_charset(cs)) { jb_raw(o, s, n); return; }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { jb_raw(o, (const char*)&c, 1); continue; }
        char u[2] = { (char)(0xC0 | (c >> 6)), (char)(0x80 | (c & 0x3F)) };
        jb_raw(o, u, 2);
    }
}

// valore d'intestazione con parole codificate "=?utf-8?B?...?=" / "=?iso-8859-1?Q?...?=" -> UTF-8
static void rfc2047(const char* in, size_t n, char* out, size_t outsz) {
    JsonBuf o = {0};
    size_t i = 0;
    bool last_encoded = false;
    while (i < n) {
        if (in[i] == '=' && i + 1 < n && in[i + 1] == '?') {
            const char* cs = in + i + 2;
            const char* q1 = memchr(cs, '?', n - (size_t)(cs - in));
            if (q1 && q1 + 2 < in + n && q1[2] == '?') {
                char enc = (char)toupper((unsigned char)q1[1]);
                const char* txt = q1 + 3;
                const char* endw = NULL;
                for (const char* p = txt; p + 1 < in + n; p++) if (p[0] == '?' && p[1] == '=') { endw = p; break; }
                if (endw && (enc == 'B' || enc == 'Q')) {
                    char charset[40];
                    snprintf(charset, sizeof(charset), "%.*s", (int)(q1 - cs), cs);
                    char* star = strchr(charset, '*');            // RFC 2231: "utf-8*it"
                    if (star) *star = '\0';
                    JsonBuf raw = {0};
                    if (enc == 'B') b64_decode_to(&raw, txt, (size_t)(endw - txt));
                    else qp_decode_to(&raw, txt, (size_t)(endw - txt), true);
                    if (raw.data) to_utf8(&o, raw.data, raw.len, charset);
                    free(raw.data);
                    i = (size_t)(endw + 2 - in);
                    last_encoded = true;
                    continue;
                }
            }
        }
        if (last_encoded && (in[i] == ' ' || in[i] == '\t')) {     // spazi tra due parole codificate: spariscono
            size_t j = i;
            while (j < n && (in[j] == ' ' || in[j] == '\t')) j++;
            if (j + 1 < n && in[j] == '=' && in[j + 1] == '?') { i = j; continue; }
        }
        last_encoded = false;
        jb_raw(&o, in + i, 1);
        i++;
    }
    snprintf(out, outsz, "%.*s", o.data ? (int)o.len : 0, o.data ? o.data : "");
    free(o.data);
    // un taglio a metà di un carattere UTF-8 lascerebbe byte non validi
    size_t l = strlen(out);
    if (l + 1 >= outsz) {
        while (l > 0 && ((unsigned char)out[l - 1] & 0xC0) == 0x80) l--;
        if (l > 0 && ((unsigned char)out[l - 1] & 0xC0) == 0xC0) l--;
        out[l] = '\0';
    }
}

// ── intestazioni ────────────────────────────────────────────────

// lunghezza del blocco delle intestazioni (fino alla riga vuota esclusa) e inizio del corpo
static size_t head_end(const char* p, size_t n, size_t* body) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != '\n') continue;
        if (i + 1 < n && p[i + 1] == '\n') { *body = i + 2; return i + 1; }
        if (i + 2 < n && p[i + 1] == '\r' && p[i + 2] == '\n') { *body = i + 3; return i + 1; }
    }
    *body = n;
    return n;
}

// valore grezzo (righe di continuazione unite) dell'intestazione name; false se manca
static bool hdr_raw(const char* h, size_t hl, const char* name, JsonBuf* out) {
    size_t nl = strlen(name);
    for (size_t i = 0; i < hl; ) {
        size_t e = i;
        while (e < hl && h[e] != '\n') e++;
        if (e - i > nl && h[i + nl] == ':' && !strncasecmp(h + i, name, nl)) {
            size_t v = i + nl + 1;
            for (;;) {
                while (v < e && (h[v] == ' ' || h[v] == '\t')) v++;
                size_t ve = e;
                while (ve > v && (h[ve - 1] == '\r' || h[ve - 1] == ' ')) ve--;
                if (out->len && ve > v) jb_lit(out, " ");
                jb_raw(out, h + v, ve - v);
                if (e + 1 < hl && (h[e + 1] == ' ' || h[e + 1] == '\t')) {      // continua sotto
                    v = e + 1;
                    e = v;
                    while (e < hl && h[e] != '\n') e++;
                } else break;
            }
            if (!out->data) jb_raw(out, "", 0);
            return true;
        }
        i = e + 1;
    }
    return false;
}

static bool hdr_get(const char* h, size_t hl, const char* name, char* out, size_t outsz) {
    JsonBuf r = {0};
    bool ok = hdr_raw(h, hl, name, &r);
    if (ok && r.data) rfc2047(r.data, r.len, out, outsz);
    else out[0] = '\0';
    free(r.data);
    return ok;
}

// parametro di un'intestazione: 'charset="utf-8"', 'boundary=abc', "filename*=utf-8''nome%20file"
static void hdr_param(const char* v, const char* key, char* out, size_t outsz) {
    out[0] = '\0';
    size_t kl = strlen(key);
    for (const char* p = strchr(v, ';'); p; p = strchr(p + 1, ';')) {
        const char* q = p + 1;
        while (*q == ' ' || *q == '\t') q++;
        bool ext = false;
        if (strncasecmp(q, key, kl)) continue;
        const char* a = q + kl;
        if (*a == '*') { ext = true; a++; }
        while (*a == ' ') a++;
        if (*a != '=') continue;
        a++;
        while (*a == ' ') a++;
        char tmp[512];
        size_t k = 0;
        if (*a == '"') {
            for (a++; *a && *a != '"' && k + 1 < sizeof(tmp); a++) {
                if (*a == '\\' && a[1]) a++;
                tmp[k++] = *a;
            }
        } else while (*a && *a != ';' && *a != ' ' && k + 1 < sizeof(tmp)) tmp[k++] = *a++;
        tmp[k] = '\0';
        if (ext) {                                   // charset''valore%XX
            const char* t = strstr(tmp, "''");
            const char* s = t ? t + 2 : tmp;
            size_t j = 0;
            for (; *s && j + 1 < outsz; s++) {
                if (*s == '%' && hexv((unsigned char)s[1]) >= 0 && hexv((unsigned char)s[2]) >= 0) {
                    out[j++] = (char)(hexv((unsigned char)s[1]) * 16 + hexv((unsigned char)s[2]));
                    s += 2;
                } else out[j++] = *s;
            }
            out[j] = '\0';
        } else rfc2047(tmp, strlen(tmp), out, outsz);
        return;
    }
}

// ── parti MIME ──────────────────────────────────────────────────

typedef struct {
    const char* p;                   // corpo codificato
    size_t      n;
    char        name[256];
    char        ctype[128];
    char        enc[64];
} MimeAtt;

typedef struct {
    JsonBuf text, html;
    bool    has_text, has_html;
    MimeAtt* att;                    // tutti gli allegati (P3.11: con att[64] quelli dopo il 64° sparivano)
    int     natt, cap_att;
} Mime;

static void decode_body(JsonBuf* o, const char* p, size_t n, const char* enc, const char* charset) {
    JsonBuf raw = {0};
    if (!strcasecmp(enc, "base64")) b64_decode_to(&raw, p, n);
    else if (!strcasecmp(enc, "quoted-printable")) qp_decode_to(&raw, p, n, false);
    else jb_raw(&raw, p, n);
    if (raw.data) to_utf8(o, raw.data, raw.len, charset);
    free(raw.data);
}

static void mime_walk(const char* p, size_t n, Mime* m, int depth) {
    size_t body;
    size_t hl = head_end(p, n, &body);
    char ct[512], cte[64], cd[512];
    hdr_get(p, hl, "Content-Type", ct, sizeof(ct));
    hdr_get(p, hl, "Content-Transfer-Encoding", cte, sizeof(cte));
    hdr_get(p, hl, "Content-Disposition", cd, sizeof(cd));
    char type[128];
    size_t tl = strcspn(ct, "; \t");
    snprintf(type, sizeof(type), "%.*s", (int)(tl < sizeof(type) ? tl : sizeof(type) - 1), ct);
    for (char* c = type; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (!type[0]) snprintf(type, sizeof(type), "text/plain");
    for (char* c = cte; *c; c++) if (*c == ' ') *c = '\0';
    const char* b = p + body;
    size_t bn = n - body;

    if (!strncmp(type, "multipart/", 10) && depth < 12) {
        char bnd[256];
        hdr_param(ct, "boundary", bnd, sizeof(bnd));
        size_t bl = strlen(bnd);
        if (!bl) return;
        const char* part = NULL;
        for (size_t i = 0; i < bn; ) {
            size_t e = i;
            while (e < bn && b[e] != '\n') e++;
            if (e - i >= bl + 2 && b[i] == '-' && b[i + 1] == '-' && !memcmp(b + i + 2, bnd, bl)) {
                if (part) {
                    size_t end = i;                          // il CRLF prima del separatore è suo
                    if (end > 0 && b[end - 1] == '\n') end--;
                    if (end > 0 && b[end - 1] == '\r') end--;
                    if (end > (size_t)(part - b)) mime_walk(part, end - (size_t)(part - b), m, depth + 1);
                }
                if (e - i >= bl + 4 && b[i + 2 + bl] == '-' && b[i + 3 + bl] == '-') return;   // --confine--
                part = b + e + 1;
            }
            i = e + 1;
        }
        return;
    }
    if (!strcmp(type, "message/rfc822") && depth < 12) { mime_walk(b, bn, m, depth + 1); return; }

    char name[256] = "";
    hdr_param(cd, "filename", name, sizeof(name));
    if (!name[0]) hdr_param(ct, "name", name, sizeof(name));
    bool attachment = !strncasecmp(cd, "attachment", 10) || (name[0] && strncmp(type, "text/", 5));
    char charset[64];
    hdr_param(ct, "charset", charset, sizeof(charset));
    if (!attachment && !strcmp(type, "text/plain") && !m->has_text) {
        decode_body(&m->text, b, bn, cte, charset);
        m->has_text = true;
    } else if (!attachment && !strcmp(type, "text/html") && !m->has_html) {
        decode_body(&m->html, b, bn, cte, charset);
        m->has_html = true;
    } else {
        if (m->natt == m->cap_att) {
            int nc = m->cap_att ? m->cap_att * 2 : 8;
            MimeAtt* g = realloc(m->att, sizeof(MimeAtt) * (size_t)nc);
            if (!g) return;                  // senza memoria l'allegato non si elenca (il messaggio .eml resta intero)
            m->att = g;
            m->cap_att = nc;
        }
        MimeAtt* a = &m->att[m->natt++];
        a->p = b;
        a->n = bn;
        snprintf(a->name, sizeof(a->name), "%s", name[0] ? name : "attachment");
        snprintf(a->ctype, sizeof(a->ctype), "%s", type);
        snprintf(a->enc, sizeof(a->enc), "%s", cte);
    }
}

static void mime_free(Mime* m) { free(m->text.data); free(m->html.data); free(m->att); }

// ── archivio ────────────────────────────────────────────────────

static void eml_path(const MailStore* m, long id, char* out, size_t n) { snprintf(out, n, "%s/%ld.eml", m->dir, id); }

static char* read_file(const char* path, size_t* n, size_t max) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    JsonBuf b = {0};
    char chunk[65536];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 && b.len < max) jb_raw(&b, chunk, got);
    fclose(f);
    if (b.oom) { free(b.data); return NULL; }
    if (!b.data) jb_raw(&b, "", 0);
    *n = b.len;
    return b.data;
}

// riassunto (mittente, destinatari, oggetto) dalle intestazioni del messaggio
static void summarize(MailEnt* e, const char* p, size_t n) {
    size_t body;
    size_t hl = head_end(p, n, &body);
    hdr_get(p, hl, "From", e->from, sizeof(e->from));
    if (!e->from[0]) hdr_get(p, hl, "Return-Path", e->from, sizeof(e->from));
    if (!hdr_get(p, hl, "X-SegVault-Rcpt", e->to, sizeof(e->to))) hdr_get(p, hl, "To", e->to, sizeof(e->to));
    hdr_get(p, hl, "Subject", e->subject, sizeof(e->subject));
    hdr_get(p, hl, "X-SegVault-Site", e->site, sizeof(e->site));
}

static void add_entry(MailStore* m, const MailEnt* e) {
    if (m->n == m->cap) {
        int nc = m->cap ? m->cap * 2 : 64;
        MailEnt* nv = realloc(m->v, sizeof(MailEnt) * (size_t)nc);
        if (!nv) return;
        m->v = nv;
        m->cap = nc;
    }
    int i = m->n;                                       // in ordine di id
    while (i > 0 && m->v[i - 1].id > e->id) { m->v[i] = m->v[i - 1]; i--; }
    m->v[i] = *e;
    m->n++;
    m->total += e->size;
}

MailStore* mail_store_open(const char* dir, char* err, size_t errsz) {
    MailStore* m = calloc(1, sizeof(MailStore));
    if (!m) { snprintf(err, errsz, "out of memory"); return NULL; }
    m->dir = strdup(dir);
    size_t l = m->dir ? strlen(m->dir) : 0;
    while (l > 1 && (m->dir[l - 1] == '/' || m->dir[l - 1] == '\\')) m->dir[--l] = '\0';
    mx_init(&m->mx);
    m->next_id = 1;
    m->max_keep = MAIL_MAX_KEEP;
    m->max_bytes = MAIL_MAX_BYTES;
    struct stat st;
    if (stat(m->dir, &st) != 0) mkdir_p(m->dir);
    DIR* d = opendir(m->dir);
    if (!d) { snprintf(err, errsz, "cannot open the mail folder %.200s", dir); mail_store_free(m); return NULL; }
    struct dirent* de;
    while ((de = readdir(d))) {
        char* end;
        long id = strtol(de->d_name, &end, 10);
        if (id <= 0 || strcmp(end, ".eml")) continue;
        MailEnt e;
        memset(&e, 0, sizeof(e));
        e.id = id;
        char path[1200];
        eml_path(m, id, path, sizeof(path));
        if (stat(path, &st) != 0) continue;
        e.when = (long long)st.st_mtime;
        e.size = (long long)st.st_size;
        size_t n;
        char* p = read_file(path, &n, 64 * 1024);        // le intestazioni bastano
        if (p) { summarize(&e, p, n); free(p); }
        add_entry(m, &e);
        if (id >= m->next_id) m->next_id = id + 1;
    }
    closedir(d);
    return m;
}

void mail_store_free(MailStore* m) {
    if (!m) return;
    mx_destroy(&m->mx);
    free(m->relay_ca);
    free(m->v);
    free(m->dir);
    free(m);
}

int mail_count(MailStore* m) {
    mx_lock(&m->mx);
    int n = m->n;
    mx_unlock(&m->mx);
    return n;
}

static void remove_at(MailStore* m, int i) {
    atomic_fetch_add(&m->seq, 1);
    char path[1200];
    eml_path(m, m->v[i].id, path, sizeof(path));
    remove(path);
    m->total -= m->v[i].size;
    memmove(m->v + i, m->v + i + 1, sizeof(MailEnt) * (size_t)(m->n - i - 1));
    m->n--;
}

// i più vecchi se ce ne sono troppi o occupano troppo (con m->mx); il più recente resta, anche se da solo è oltre
static void prune(MailStore* m) {
    while (m->n > 1 && (m->n > m->max_keep || m->total > m->max_bytes)) remove_at(m, 0);
}

void mail_set_limits(MailStore* m, int max_count, long long max_bytes) {
    mx_lock(&m->mx);
    m->max_keep = max_count > 0 ? max_count : MAIL_MAX_KEEP;
    m->max_bytes = max_bytes > 0 ? max_bytes : MAIL_MAX_BYTES;
    prune(m);
    mx_unlock(&m->mx);
}

int mail_recent(MailStore* m, MailBrief* out, int max) {
    mx_lock(&m->mx);
    int k = 0;
    for (int i = m->n - 1; i >= 0 && k < max; i--, k++) {
        const MailEnt* e = &m->v[i];
        out[k].id = e->id;
        out[k].when = e->when;
        snprintf(out[k].site, sizeof(out[k].site), "%s", e->site);
        snprintf(out[k].from, sizeof(out[k].from), "%s", e->from);
        snprintf(out[k].subject, sizeof(out[k].subject), "%s", e->subject);
    }
    mx_unlock(&m->mx);
    return k;
}

long long mail_bytes(MailStore* m) {
    mx_lock(&m->mx);
    long long b = m->total;
    mx_unlock(&m->mx);
    return b;
}

// salva un messaggio arrivato; ritorna l'id (0 se non si è potuto scrivere)
// site: il nome utente di AUTH (convenzione di Herd: utente = casella). Senza, la casella del sito dalla cartella
// dello script che ha chiamato mail() (X-SegVault-Dir, scritta da mail_sendmail_main)
static long store_message(MailStore* m, const char* client, const char* site, const char* from, char rcpt[][256], int nrcpt,
                          const char* data, size_t n) {
    char box[64] = "";
    site_clean(box, sizeof(box), site, strlen(site));
    static const char dh[] = "X-SegVault-Dir: ";   // prima riga, messa da mail_sendmail_main: si usa e si toglie (è un percorso locale)
    const char* nl = n > sizeof(dh) && !strncasecmp(data, dh, sizeof(dh) - 1) ? memchr(data, '\n', n) : NULL;
    if (nl) {
        char dir[1024], got[64] = "";
        size_t dl = (size_t)(nl - data) - (sizeof(dh) - 1);
        if (dl && data[sizeof(dh) - 1 + dl - 1] == '\r') dl--;
        if (!box[0] && m->site_of && dl < sizeof(dir)) {
            memcpy(dir, data + sizeof(dh) - 1, dl);
            dir[dl] = 0;
            if (m->site_of(m->site_ud, dir, got, sizeof(got))) site_clean(box, sizeof(box), got, strlen(got));
        }
        n -= (size_t)(nl + 1 - data);
        data = nl + 1;
    }
    JsonBuf f = {0};
    jb_printf(&f, "Return-Path: <%s>\r\nX-SegVault-Rcpt: ", from);
    for (int i = 0; i < nrcpt; i++) jb_printf(&f, "%s%s", i ? ", " : "", rcpt[i]);
    jb_lit(&f, "\r\n");
    if (box[0]) jb_printf(&f, "X-SegVault-Site: %s\r\n", box);
    jb_raw(&f, data, n);
    if (f.oom) { free(f.data); return 0; }
    mx_lock(&m->mx);
    long id = m->next_id++;
    char path[1200];
    eml_path(m, id, path, sizeof(path));
    FILE* fp = fopen(path, "wb" SV_FE);
    bool ok = fp && fwrite(f.data, 1, f.len, fp) == f.len;
    if (fp && fclose(fp) != 0) ok = false;
    MailEnt e;
    memset(&e, 0, sizeof(e));
    if (ok) {
        e.id = id;
        e.when = (long long)time(NULL);
        e.size = (long long)f.len;
        summarize(&e, f.data, f.len);
        add_entry(m, &e);
        prune(m);
        atomic_fetch_add(&m->seq, 1);
    } else remove(path);
    mx_unlock(&m->mx);
    if (ok && m->notify) m->notify(m->notify_ud, client ? client : "", e.from, e.to, e.subject, id);
    free(f.data);
    return ok ? id : 0;
}

// ── SMTP ────────────────────────────────────────────────────────

typedef struct {
    ml_sock     fd;
    char        buf[16384];
    size_t      len, pos;
    atomic_int* stop;
} LineIn;

static bool ml_send(ml_sock fd, const char* p, size_t n) {
    while (n > 0) {
        int w = (int)send(fd, p, (int)n, SEND_FLAGS);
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

static bool reply(ml_sock fd, const char* s) { return ml_send(fd, s, strlen(s)); }

// una riga (senza CRLF) aggiunta a out; false su chiusura, tempo scaduto o stop
static bool read_line(LineIn* in, JsonBuf* out, size_t max) {
    double t0 = ml_now();
    for (;;) {
        while (in->pos < in->len) {
            char c = in->buf[in->pos++];
            if (c == '\n') {
                if (out->len && out->data[out->len - 1] == '\r') out->len--;
                if (!out->data) jb_raw(out, "", 0);
                else out->data[out->len] = '\0';
                return true;
            }
            if (out->len < max) jb_raw(out, &c, 1);
        }
        if (*in->stop || ml_now() - t0 > SMTP_IDLE_MS) return false;
        SvPoll pv = { in->fd, 1, 0 };                        // poll: descrittori oltre 1024 ammessi
        int r = sv_poll(&pv, 1, 200);
        if (r <= 0) continue;
        int got = (int)recv(in->fd, in->buf, (int)sizeof(in->buf), 0);
        if (got <= 0) return false;
        in->len = (size_t)got;
        in->pos = 0;
    }
}

// indirizzo tra < > dopo "MAIL FROM:" / "RCPT TO:"
static void smtp_addr(const char* arg, char* out, size_t n) {
    while (*arg == ' ') arg++;
    const char* lt = strchr(arg, '<');
    const char* gt = lt ? strchr(lt, '>') : NULL;
    if (lt && gt) snprintf(out, n, "%.*s", (int)(gt - lt - 1), lt + 1);
    else snprintf(out, n, "%.*s", (int)strcspn(arg, " "), arg);
}

void mail_smtp_serve(MailStore* m, ml_sock fd, const char* client, atomic_int* stop) {
    LineIn in = { .fd = fd, .stop = stop };
    char from[256] = "", user[256] = "";
    char (*rcpt)[256] = malloc(sizeof(char[MAX_RCPT][256]));
    int nrcpt = 0;
    bool have_from = false;
    if (!rcpt) return;
    if (!reply(fd, "220 segvault ESMTP SegVault mail catcher (messages are kept, never delivered)\r\n")) { free(rcpt); return; }
    for (;;) {
        JsonBuf line = {0};
        if (!read_line(&in, &line, 4096)) { free(line.data); free(rcpt); return; }
        char* l = line.data;
        char verb[16];
        size_t vl = strcspn(l, " ");
        snprintf(verb, sizeof(verb), "%.*s", (int)(vl < 15 ? vl : 15), l);
        for (char* c = verb; *c; c++) *c = (char)toupper((unsigned char)*c);
        const char* arg = l + vl;
        while (*arg == ' ') arg++;
        bool ok = true;
        if (!strcmp(verb, "EHLO")) {
            ok = reply(fd, "250-segvault\r\n250-SIZE 33554432\r\n250-8BITMIME\r\n250-SMTPUTF8\r\n250-PIPELINING\r\n"
                           "250-AUTH PLAIN LOGIN\r\n250-AUTH=PLAIN LOGIN\r\n250 ENHANCEDSTATUSCODES\r\n");
        } else if (!strcmp(verb, "HELO")) {
            ok = reply(fd, "250 segvault\r\n");
        } else if (!strcmp(verb, "AUTH")) {
            // qualsiasi credenziale va bene: l'app è configurata come in produzione. Il nome utente sceglie la casella
            // (P4.14, come Herd: MAIL_USERNAME=blog -> casella "blog")
            if (!strncasecmp(arg, "PLAIN", 5)) {
                JsonBuf x = {0}, d = {0};
                const char* a64 = arg + 5;
                while (*a64 == ' ') a64++;
                if (!*a64) { ok = reply(fd, "334 \r\n") && read_line(&in, &x, 4096); a64 = x.data ? x.data : ""; }
                b64_decode_to(&d, a64, strlen(a64));          // authzid \0 authcid \0 password
                const char* u = d.data ? memchr(d.data, '\0', d.len) : NULL;
                if (u && (size_t)(u + 1 - d.data) < d.len) snprintf(user, sizeof(user), "%.*s", (int)strnlen(u + 1, d.len - (size_t)(u + 1 - d.data)), u + 1);
                free(x.data);
                free(d.data);
                ok = ok && reply(fd, "235 2.7.0 Authentication successful\r\n");
            } else if (!strncasecmp(arg, "LOGIN", 5)) {
                JsonBuf x = {0}, d = {0};
                const char* a64 = arg + 5;
                while (*a64 == ' ') a64++;
                if (!*a64) { ok = reply(fd, "334 VXNlcm5hbWU6\r\n") && read_line(&in, &x, 4096); a64 = x.data ? x.data : ""; }
                b64_decode_to(&d, a64, strlen(a64));
                snprintf(user, sizeof(user), "%.*s", (int)(d.len < 255 ? d.len : 255), d.data ? d.data : "");
                x.len = 0;
                ok = ok && reply(fd, "334 UGFzc3dvcmQ6\r\n") && read_line(&in, &x, 4096);
                free(x.data);
                free(d.data);
                ok = ok && reply(fd, "235 2.7.0 Authentication successful\r\n");
            } else ok = reply(fd, "504 5.5.4 Unrecognized authentication type\r\n");
        } else if (!strcmp(verb, "MAIL") && !strncasecmp(arg, "FROM:", 5)) {
            smtp_addr(arg + 5, from, sizeof(from));
            have_from = true;
            nrcpt = 0;
            ok = reply(fd, "250 2.1.0 Ok\r\n");
        } else if (!strcmp(verb, "RCPT") && !strncasecmp(arg, "TO:", 3)) {
            if (!have_from) ok = reply(fd, "503 5.5.1 Need MAIL first\r\n");
            else if (nrcpt >= MAX_RCPT) ok = reply(fd, "452 4.5.3 Too many recipients\r\n");
            else { smtp_addr(arg + 3, rcpt[nrcpt++], sizeof(rcpt[0])); ok = reply(fd, "250 2.1.5 Ok\r\n"); }
        } else if (!strcmp(verb, "DATA")) {
            if (!have_from || !nrcpt) ok = reply(fd, "503 5.5.1 Need MAIL and RCPT first\r\n");
            else if ((ok = reply(fd, "354 End data with <CR><LF>.<CR><LF>\r\n"))) {
                JsonBuf msg = {0};
                bool too_big = false;
                for (;;) {
                    JsonBuf dl = {0};
                    if (!read_line(&in, &dl, MAIL_MAX_SIZE)) { free(dl.data); free(msg.data); free(line.data); free(rcpt); return; }
                    if (dl.len == 1 && dl.data[0] == '.') { free(dl.data); break; }
                    const char* t = dl.data && dl.data[0] == '.' ? dl.data + 1 : dl.data;   // ".." -> "."
                    size_t tn = dl.data && dl.data[0] == '.' ? dl.len - 1 : dl.len;
                    if (msg.len + tn + 2 > MAIL_MAX_SIZE) too_big = true;
                    else { if (t) jb_raw(&msg, t, tn); jb_lit(&msg, "\r\n"); }
                    free(dl.data);
                }
                if (too_big || msg.oom) ok = reply(fd, "552 5.3.4 Message too big\r\n");
                else {
                    long id = store_message(m, client, user, from, rcpt, nrcpt, msg.data ? msg.data : "", msg.len);
                    char r[96];
                    if (id) snprintf(r, sizeof(r), "250 2.0.0 Ok: queued as %ld\r\n", id);
                    else snprintf(r, sizeof(r), "451 4.3.0 Cannot store the message\r\n");
                    ok = reply(fd, r);
                }
                free(msg.data);
                have_from = false;
                nrcpt = 0;
            }
        } else if (!strcmp(verb, "RSET")) {
            have_from = false; nrcpt = 0;
            ok = reply(fd, "250 2.0.0 Ok\r\n");
        } else if (!strcmp(verb, "NOOP")) {
            ok = reply(fd, "250 2.0.0 Ok\r\n");
        } else if (!strcmp(verb, "VRFY")) {
            ok = reply(fd, "252 2.5.0 Cannot verify, but will accept\r\n");
        } else if (!strcmp(verb, "STARTTLS")) {
            ok = reply(fd, "454 4.7.0 TLS not available (use an unencrypted connection to the local catcher)\r\n");
        } else if (!strcmp(verb, "QUIT")) {
            reply(fd, "221 2.0.0 Bye\r\n");
            free(line.data);
            free(rcpt);
            return;
        } else ok = reply(fd, "500 5.5.2 Command not recognized\r\n");
        free(line.data);
        if (!ok) { free(rcpt); return; }
    }
}

// ── web ─────────────────────────────────────────────────────────

static const char MAIL_PAGE[] =
"<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<link rel=\"icon\" href=\"" APP_ICON_PNG "\"><title>SegVault Mail</title><style>"
":root{--bg:#f6f7f9;--fg:#1d2330;--mut:#667085;--card:#fff;--line:#e4e7ec;--acc:#2563eb;--sel:#e8effd}"
"@media(prefers-color-scheme:dark){:root{--bg:#111318;--fg:#e6e8ec;--mut:#98a2b3;--card:#1a1d24;--line:#2a2f3a;--acc:#60a5fa;--sel:#1e2a44}}"
"*{box-sizing:border-box}html,body{height:100%}body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif;display:flex;flex-direction:column}"
"header{display:flex;align-items:center;gap:12px;padding:10px 16px;border-bottom:1px solid var(--line);background:var(--card)}"
"header h1{font-size:16px;margin:0}header .sp{flex:1}button{font:inherit;border:1px solid var(--line);background:var(--card);color:var(--fg);border-radius:6px;padding:4px 10px;cursor:pointer}"
"button:hover{border-color:var(--acc)}input{font:inherit;border:1px solid var(--line);background:var(--bg);color:var(--fg);border-radius:6px;padding:4px 8px;width:220px;max-width:40vw}"
".wrap{flex:1;display:flex;min-height:0}#list{width:38%;min-width:260px;max-width:480px;overflow:auto;border-right:1px solid var(--line);background:var(--card)}"
".it{padding:9px 14px;border-bottom:1px solid var(--line);cursor:pointer}.it:hover{background:var(--bg)}.it.sel{background:var(--sel)}"
".it .s{font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.it .m{color:var(--mut);font-size:12.5px;display:flex;gap:8px}.it .m span:first-child{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
"#view{flex:1;display:flex;flex-direction:column;min-width:0}#meta{padding:14px 18px;border-bottom:1px solid var(--line)}#meta h2{margin:0 0 6px;font-size:18px}"
"#meta table td{padding:1px 10px 1px 0;vertical-align:top}#meta td:first-child{color:var(--mut)}.tabs{display:flex;gap:6px;padding:8px 18px;border-bottom:1px solid var(--line)}"
".tabs button.on{border-color:var(--acc);color:var(--acc)}#body{flex:1;min-height:0;overflow:auto}#body iframe{border:0;width:100%;height:100%;background:#fff}"
"#body pre{margin:0;padding:16px 18px;white-space:pre-wrap;word-break:break-word;font:13px ui-monospace,SFMono-Regular,Menlo,Consolas,monospace}"
".empty{color:var(--mut);padding:40px;text-align:center}.att a{margin-right:12px}"
".chk{padding:14px 18px}.chk p{color:var(--mut);margin:0 0 10px}.ci{border-left:3px solid var(--line);padding:6px 10px;margin:6px 0;background:var(--card)}"
".ci b{text-transform:uppercase;font-size:11px;margin-right:6px}.ci.error{border-color:#dc2626}.ci.warning{border-color:#d97706}.ci.info{border-color:var(--acc)}.ci.ok{border-color:#16a34a}.ci code{font-size:12px;word-break:break-all}"
"@media(max-width:700px){.wrap{flex-direction:column}#list{width:auto;max-width:none;max-height:40vh;border-right:0;border-bottom:1px solid var(--line)}}"
"</style></head><body><header><h1>&#9993; SegVault Mail</h1><span id=\"cnt\" style=\"color:var(--mut)\"></span><span class=\"sp\"></span>"
"<select id=\"site\" hidden></select><input id=\"q\" placeholder=\"Search\"><button id=\"clr\">Delete all</button></header>"
"<div class=\"wrap\"><div id=\"list\"></div><div id=\"view\"><div class=\"empty\">Messages sent to the SMTP port appear here.</div></div></div>"
"<script>"
"let msgs=[],cur=null,tab='html',sig='';const $=s=>document.querySelector(s);"
"const esc=s=>String(s).replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));"
"function when(t){const d=new Date(t*1000),n=new Date();return d.toDateString()==n.toDateString()?d.toLocaleTimeString():d.toLocaleString()}"
"function size(n){return n<1024?n+' B':n<1048576?(n/1024).toFixed(1)+' KB':(n/1048576).toFixed(1)+' MB'}"
"const H={'X-SegVault-Admin':'1'},P=new URLSearchParams(location.search);"   // (le modifiche lo vogliono: vedi admin_route in server.c)
"async function load(){try{const r=await fetch('api/messages');const j=await r.json();const s=JSON.stringify(j.messages.map(m=>m.id));"
"msgs=j.messages;$('#cnt').textContent=msgs.length+' message'+(msgs.length==1?'':'s');if(s!=sig){sig=s;boxes();list()}}catch(e){}}"
// caselle dei siti (P4.14): il menu compare quando almeno un messaggio ne ha una
"function boxes(){const b=[...new Set(msgs.map(m=>m.site).filter(x=>x))].sort(),e=$('#site'),c=e.value||P.get('site')||'';"
"e.hidden=!b.length&&!c;e.innerHTML='<option value=\"\">All sites</option>'+[...new Set(c?[...b,c]:b)].map(x=>'<option'+(x==c?' selected':'')+'>'+esc(x)+'</option>').join('')}"
"function list(){const q=$('#q').value.toLowerCase(),st=$('#site').value;const v=msgs.filter(m=>(!st||m.site==st)&&(!q||(m.subject+' '+m.from+' '+m.to).toLowerCase().includes(q)));"
"$('#list').innerHTML=v.length?v.map(m=>'<div class=\"it'+(m.id==cur?' sel':'')+'\" data-id=\"'+m.id+'\"><div class=\"s\">'+esc(m.subject||'(no subject)')+'</div>"
"<div class=\"m\"><span>'+(m.site?'['+esc(m.site)+'] ':'')+esc(m.to)+'</span><span>'+when(m.time)+'</span></div></div>').join(''):'<div class=\"empty\">No messages</div>';"
"document.querySelectorAll('.it').forEach(e=>e.onclick=()=>show(+e.dataset.id))}"
"async function show(id){cur=id;list();const r=await fetch('api/messages/'+id);if(!r.ok){$('#view').innerHTML='<div class=\"empty\">Message deleted</div>';return}const m=await r.json();"
"if(!m.html&&tab=='html')tab='text';let h='<div id=\"meta\"><h2>'+esc(m.subject||'(no subject)')+'</h2><table>'+"
"'<tr><td>From</td><td>'+esc(m.from)+'</td></tr><tr><td>To</td><td>'+esc(m.to)+'</td></tr>'+(m.cc?'<tr><td>Cc</td><td>'+esc(m.cc)+'</td></tr>':'')+"
"'<tr><td>Date</td><td>'+esc(m.date||when(m.time))+'</td></tr><tr><td>Size</td><td>'+size(m.size)+' &middot; <a href=\"'+id+'.eml\" download>.eml</a> &middot; <a href=\"#\" id=\"del\">delete</a> &middot; <a href=\"#\" id=\"rel\" title=\"Send it for real through the SMTP server given with --mail-relay\">release</a> <span id=\"relmsg\"></span></td></tr>'+"
"(m.attachments.length?'<tr><td>Files</td><td class=\"att\">'+m.attachments.map((a,i)=>'<a href=\"'+id+'/att/'+i+'\" download=\"'+esc(a.name)+'\">'+esc(a.name)+'</a> <span style=\"color:var(--mut)\">'+size(a.size)+'</span>').join(' ')+'</td></tr>':'')+"
"'</table></div><div class=\"tabs\">'+(m.html?'<button data-t=\"html\">HTML</button>':'')+'<button data-t=\"text\">Text</button><button data-t=\"source\">Source</button><button data-t=\"check\">Checks</button></div><div id=\"body\"></div>';"
"$('#view').innerHTML=h;document.querySelectorAll('.tabs button').forEach(b=>{b.classList.toggle('on',b.dataset.t==tab);b.onclick=()=>{tab=b.dataset.t;show(id)}});"
"$('#del').onclick=async e=>{e.preventDefault();await fetch('api/messages/'+id,{method:'DELETE',headers:H});cur=null;$('#view').innerHTML='';load()};"
"$('#rel').onclick=async e=>{e.preventDefault();const to=prompt('Send this message for real to (comma separated):',m.to);if(!to)return;$('#relmsg').textContent='sending...';"
"try{const r=await fetch('api/messages/'+id+'/release?to='+encodeURIComponent(to),{method:'POST',headers:H});const j=await r.json();"
"$('#relmsg').textContent=j.ok?'sent ('+j.accepted+' accepted)'+(j.warning?': '+j.warning:''):j.error}catch(x){$('#relmsg').textContent=String(x)}};"
"if(tab=='html')$('#body').innerHTML='<iframe sandbox src=\"'+id+'.html\"></iframe>';"
"else if(tab=='text')$('#body').innerHTML='<pre>'+esc(m.text||'')+'</pre>';"
"else if(tab=='check'){const c=await (await fetch('api/messages/'+id+'/check')).json();"
"$('#body').innerHTML='<div class=\"chk\"><p>'+c.links+' link'+(c.links==1?'':'s')+', '+c.images+' image'+(c.images==1?'':'s')+' &middot; checked here, nothing is fetched</p>'+"
"(c.issues.length?c.issues.map(i=>'<div class=\"ci '+i.level+'\"><b>'+i.level+'</b> '+esc(i.message)+(i.detail?'<br><code>'+esc(i.detail)+'</code>':'')+'</div>').join(''):'<div class=\"ci ok\">No problems found</div>')+'</div>'}"
"else{const s=await (await fetch(id+'.eml')).text();$('#body').innerHTML='<pre>'+esc(s)+'</pre>'}}"
"$('#q').oninput=list;$('#site').onchange=list;$('#clr').onclick=async()=>{if(!msgs.length)return;await fetch('api/messages',{method:'DELETE',headers:H});cur=null;$('#view').innerHTML='';load()};"
"let poll=setInterval(load,15000);load().then(()=>{if(P.get('id'))show(+P.get('id'))});"
"try{const es=new EventSource('api/events');es.onmessage=()=>load();es.onerror=()=>{if(es.readyState==2){clearInterval(poll);poll=setInterval(load,1500)}}}catch(e){clearInterval(poll);poll=setInterval(load,1500)}"
"</script></body></html>";

static int find_idx(MailStore* m, long id) {
    for (int i = 0; i < m->n; i++) if (m->v[i].id == id) return i;
    return -1;
}

static bool contains_ci(const char* hay, const char* needle) {
    size_t nl = strlen(needle);
    if (!nl) return true;
    for (; *hay; hay++) if (!strncasecmp(hay, needle, nl)) return true;
    return false;
}

static void query_val(const char* q, const char* key, char* out, size_t n) {
    out[0] = '\0';
    size_t kl = strlen(key);
    for (const char* p = q; p && *p; ) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char* v = p + kl + 1;
            size_t j = 0;
            for (; *v && *v != '&' && j + 1 < n; v++) {
                if (*v == '+') out[j++] = ' ';
                else if (*v == '%' && hexv((unsigned char)v[1]) >= 0 && hexv((unsigned char)v[2]) >= 0) {
                    out[j++] = (char)(hexv((unsigned char)v[1]) * 16 + hexv((unsigned char)v[2]));
                    v += 2;
                } else out[j++] = *v;
            }
            out[j] = '\0';
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

static void ent_json(JsonBuf* o, const MailEnt* e) {
    jb_printf(o, "{\"id\":%ld,\"time\":%lld,\"size\":%lld,\"from\":", e->id, e->when, e->size);
    jb_str(o, e->from);
    jb_lit(o, ",\"to\":");
    jb_str(o, e->to);
    jb_lit(o, ",\"subject\":");
    jb_str(o, e->subject);
    jb_lit(o, ",\"site\":");
    jb_str(o, e->site);
    jb_lit(o, "}");
}

// messaggio letto dal disco (NULL se non c'è più)
static char* load_msg(MailStore* m, long id, size_t* n, MailEnt* ent) {
    mx_lock(&m->mx);
    int i = find_idx(m, id);
    if (i >= 0 && ent) *ent = m->v[i];
    mx_unlock(&m->mx);
    if (i < 0) return NULL;
    char path[1200];
    eml_path(m, id, path, sizeof(path));
    return read_file(path, n, MAIL_MAX_SIZE + 4096);
}

// ── inoltro a un server SMTP vero (P4.14) ───────────────────────

static void pct_decode(const char* s, size_t n, char* out, size_t outsz) {   // user:pass dell'indirizzo
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < outsz; i++) {
        if (s[i] == '%' && i + 2 < n && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) { out[k++] = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])); i += 2; }
        else out[k++] = s[i];
    }
    out[k] = '\0';
}

bool mail_set_relay(MailStore* m, const char* url, const char* ca_file, char* err, size_t errsz) {
    mx_lock(&m->mx);
    m->relay_mode = RELAY_OFF;
    m->relay_user[0] = m->relay_pass[0] = m->relay_host[0] = '\0';
    free(m->relay_ca);
    m->relay_ca = ca_file && ca_file[0] ? strdup(ca_file) : NULL;
    mx_unlock(&m->mx);
    if (!url || !url[0]) return true;
    int mode, port;
    const char* p;
    if (!strncmp(url, "smtp://", 7)) { mode = RELAY_STARTTLS; port = 587; p = url + 7; }
    else if (!strncmp(url, "smtps://", 8)) { mode = RELAY_TLS; port = 465; p = url + 8; }
    else if (!strncmp(url, "smtp+plain://", 13)) { mode = RELAY_PLAIN; port = 25; p = url + 13; }
    else { snprintf(err, errsz, "mail relay: use smtp://user:password@host:587 (STARTTLS), smtps://...:465 or smtp+plain://host:25"); return false; }
    char user[256] = "", pass[256] = "", host[256];
    const char* at = strrchr(p, '@');
    if (at) {
        const char* colon = memchr(p, ':', (size_t)(at - p));
        pct_decode(p, (size_t)((colon ? colon : at) - p), user, sizeof(user));
        if (colon) pct_decode(colon + 1, (size_t)(at - colon - 1), pass, sizeof(pass));
        p = at + 1;
    }
    // la password fuori dalla riga di comando (che gli altri utenti del computer vedono con ps)
    const char* envp = getenv("SEGVAULT_MAIL_RELAY_PASSWORD");
    if (user[0] && !pass[0] && envp) snprintf(pass, sizeof(pass), "%s", envp);
    size_t hl = strcspn(p, ":/");
    if (!hl || hl >= sizeof(host)) { snprintf(err, errsz, "mail relay: no host in the address"); return false; }
    memcpy(host, p, hl);
    host[hl] = '\0';
    if (p[hl] == ':') {
        port = atoi(p + hl + 1);
        if (port <= 0 || port > 65535) { snprintf(err, errsz, "mail relay: bad port"); return false; }
    }
    if (user[0] && mode == RELAY_PLAIN && strcmp(host, "localhost") && strncmp(host, "127.", 4)) {
        snprintf(err, errsz, "mail relay: smtp+plain:// would send the password in clear text: use smtp:// (STARTTLS) or smtps://");
        return false;
    }
    mx_lock(&m->mx);
    m->relay_mode = mode;
    m->relay_port = port;
    snprintf(m->relay_host, sizeof(m->relay_host), "%s", host);
    snprintf(m->relay_user, sizeof(m->relay_user), "%s", user);
    snprintf(m->relay_pass, sizeof(m->relay_pass), "%s", pass);
    mx_unlock(&m->mx);
    return true;
}

static void b64_encode(const unsigned char* s, size_t n, char* out, size_t outsz) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t k = 0;
    for (size_t i = 0; i < n && k + 5 < outsz; i += 3) {
        unsigned v = (unsigned)s[i] << 16 | (i + 1 < n ? (unsigned)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        out[k++] = T[v >> 18 & 63];
        out[k++] = T[v >> 12 & 63];
        out[k++] = i + 1 < n ? T[v >> 6 & 63] : '=';
        out[k++] = i + 2 < n ? T[v & 63] : '=';
    }
    out[k] = '\0';
}

typedef struct { ml_sock fd; TlsConn* tls; char buf[4096]; size_t len, pos; } RelayIo;

static bool rio_send(RelayIo* r, const char* p, size_t n) { return r->tls ? tls_write(r->tls, p, n) : ml_send(r->fd, p, n); }
static int rio_getc(RelayIo* r) {
    if (r->pos == r->len) {
        int g = r->tls ? tls_read(r->tls, r->buf, (int)sizeof(r->buf)) : (int)recv(r->fd, r->buf, (int)sizeof(r->buf), 0);
        if (g <= 0) return -1;
        r->len = (size_t)g;
        r->pos = 0;
    }
    return (unsigned char)r->buf[r->pos++];
}
// una risposta (anche su più righe "250-..."): il codice, e in text tutte le righe (per le estensioni di EHLO)
static int rio_reply(RelayIo* r, char* text, size_t tn) {
    size_t k = 0;
    for (;;) {
        char line[1024];
        size_t l = 0;
        int c;
        while ((c = rio_getc(r)) >= 0 && c != '\n') if (l + 1 < sizeof(line)) line[l++] = (char)c;
        if (c < 0) return -1;
        if (l && line[l - 1] == '\r') l--;
        line[l] = '\0';
        if (k + l + 2 < tn) { memcpy(text + k, line, l); k += l; text[k++] = '\n'; text[k] = '\0'; }
        if (l < 3 || !isdigit((unsigned char)line[0])) return -1;
        if (l == 3 || line[3] == ' ') return atoi(line);
    }
}
static int rio_cmd(RelayIo* r, const char* cmd, char* text, size_t tn) {
    if (!rio_send(r, cmd, strlen(cmd))) return -1;
    return rio_reply(r, text, tn);
}
static bool ehlo_has(const char* text, const char* ext) {   // "250-AUTH PLAIN LOGIN", "250 STARTTLS"
    for (const char* l = text; *l; ) {
        size_t n = strcspn(l, "\n");
        if (n > 4 && contains_ci(l + 4, ext) && !strncasecmp(l + 4, ext, strlen(ext))) return true;
        if (n > 4 && !strncasecmp(l + 4, "AUTH", 4) && !strncasecmp(ext, "AUTH ", 5)) {   // "AUTH PLAIN LOGIN": una delle parole
            char w[256];
            snprintf(w, sizeof(w), "%.*s", (int)(n - 4), l + 4);
            for (char* t = strtok(w + 4, " "); t; t = strtok(NULL, " ")) if (!strcasecmp(t, ext + 5)) return true;
        }
        l += n;
        if (*l) l++;
    }
    return false;
}

static ml_sock relay_connect(const char* host, int port, char* err, size_t errsz) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) { snprintf(err, errsz, "mail relay: cannot resolve %s", host); return BAD_SOCK; }
    ml_sock fd = BAD_SOCK;
    for (struct addrinfo* a = res; a && fd == BAD_SOCK; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd == BAD_SOCK) continue;
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(fd, FIONBIO, &nb);
#else
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#endif
        int r = connect(fd, a->ai_addr, (int)a->ai_addrlen);
        bool ok = r == 0;
        if (!ok) {                                      // al più 10 s per collegarsi
            fd_set w;
            FD_ZERO(&w);
            FD_SET(fd, &w);
            struct timeval tv = { 10, 0 };
            int e = 0;
            socklen_t el = sizeof(e);
            ok = select((int)fd + 1, NULL, &w, NULL, &tv) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&e, &el) == 0 && e == 0;
        }
        if (!ok) { sock_close(fd); fd = BAD_SOCK; continue; }
#ifdef _WIN32
        nb = 0;
        ioctlsocket(fd, FIONBIO, &nb);
        DWORD t = 30000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof(t));
#else
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        struct timeval t = { 30, 0 };                   // una risposta che non arriva: errore, non un thread fermo
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
#endif
    }
    freeaddrinfo(res);
    if (fd == BAD_SOCK) snprintf(err, errsz, "mail relay: cannot connect to %s:%d", host, port);
    return fd;
}

// manda il messaggio id ai destinatari rcpt (separati da virgole) attraverso il server configurato; il mittente
// della busta è quello originale. Ritorna i destinatari accettati, -1 + err
static int relay_message(MailStore* m, long id, const char* rcpt_list, char* err, size_t errsz) {
    mx_lock(&m->mx);
    int mode = m->relay_mode, port = m->relay_port;
    char host[256], user[256], pass[256], ca[1024] = "";
    snprintf(host, sizeof(host), "%s", m->relay_host);
    snprintf(user, sizeof(user), "%s", m->relay_user);
    snprintf(pass, sizeof(pass), "%s", m->relay_pass);
    if (m->relay_ca) snprintf(ca, sizeof(ca), "%s", m->relay_ca);
    mx_unlock(&m->mx);
    if (mode == RELAY_OFF) { snprintf(err, errsz, "no mail relay configured (start the server with --mail-relay smtp://user:password@host:587)"); return -1; }
    size_t n;
    MailEnt e;
    char* msg = load_msg(m, id, &n, &e);
    if (!msg) { snprintf(err, errsz, "message not found"); return -1; }
    // le intestazioni aggiunte all'arrivo (Return-Path, X-SegVault-Rcpt) non partono; il mittente della busta sì
    char from[256] = "";
    size_t start = 0;
    for (int k = 0; k < 2; k++) {
        const char* l = msg + start;
        size_t ll = strcspn(l, "\n");
        if (!strncasecmp(l, "Return-Path:", 12)) {
            const char* a = memchr(l, '<', ll), *b = a ? memchr(a, '>', (size_t)(l + ll - a)) : NULL;
            if (a && b) snprintf(from, sizeof(from), "%.*s", (int)(b - a - 1), a + 1);
        } else if (strncasecmp(l, "X-SegVault-Rcpt:", 16)) break;
        start += ll + (l[ll] == '\n');
    }
    // il mittente arriva dal client SMTP che ha mandato il messaggio: niente che cambi il comando MAIL FROM
    for (const char* c = from; *c; c++)
        if ((unsigned char)*c <= ' ' || *c == '<' || *c == '>' || *c == 0x7f) { free(msg); snprintf(err, errsz, "the message has an invalid sender address"); return -1; }
    char rcpt[MAX_RCPT][256];
    int nr = 0;
    const char* list = rcpt_list && rcpt_list[0] ? rcpt_list : e.to;
    for (const char* p = list; *p && nr < MAX_RCPT; ) {
        while (*p == ' ' || *p == ',' || *p == ';') p++;
        size_t l = strcspn(p, ",;");
        while (l && p[l - 1] == ' ') l--;
        bool clean = true;                              // niente spazi, < >, caratteri di controllo: un solo indirizzo
        for (size_t q = 0; q < l && clean; q++) clean = (unsigned char)p[q] > ' ' && p[q] != '<' && p[q] != '>' && p[q] != 0x7f;
        if (l && l < 256 && memchr(p, '@', l) && clean) {
            memcpy(rcpt[nr], p, l);
            rcpt[nr++][l] = '\0';
        }
        p += strcspn(p, ",;");
    }
    if (!nr) { free(msg); snprintf(err, errsz, "no valid recipient (to=name@example.com,...)"); return -1; }
    RelayIo io;
    memset(&io, 0, sizeof(io));
    io.fd = relay_connect(host, port, err, errsz);
    if (io.fd == BAD_SOCK) { free(msg); return -1; }
    char txt[4096], cmd[1100];
    int code = -1, ok_rcpt = 0;
    const char* step = "connect";
    if (mode == RELAY_TLS && !(io.tls = tls_connect(io.fd, host, ca[0] ? ca : NULL, err, errsz))) goto fail_quiet;
    step = "greeting";
    if ((code = rio_reply(&io, txt, sizeof(txt))) != 220) goto fail;
    step = "EHLO";
    if ((code = rio_cmd(&io, "EHLO segvault.localhost\r\n", txt, sizeof(txt))) != 250) goto fail;
    if (mode == RELAY_STARTTLS) {
        step = "STARTTLS";
        if (!ehlo_has(txt, "STARTTLS")) { snprintf(err, errsz, "mail relay: %s does not offer STARTTLS (use smtps:// for port 465)", host); goto fail_quiet; }
        if ((code = rio_cmd(&io, "STARTTLS\r\n", txt, sizeof(txt))) != 220) goto fail;
        io.len = io.pos = 0;                            // niente di letto in chiaro passa dentro TLS
        if (!(io.tls = tls_connect(io.fd, host, ca[0] ? ca : NULL, err, errsz))) goto fail_quiet;
        step = "EHLO";
        if ((code = rio_cmd(&io, "EHLO segvault.localhost\r\n", txt, sizeof(txt))) != 250) goto fail;
    }
    if (user[0]) {
        step = "AUTH";
        char plain[600], b64[900];
        if (ehlo_has(txt, "AUTH PLAIN")) {
            int pl = snprintf(plain, sizeof(plain), "%c%s%c%s", 0, user, 0, pass);
            b64_encode((unsigned char*)plain, (size_t)pl, b64, sizeof(b64));
            snprintf(cmd, sizeof(cmd), "AUTH PLAIN %s\r\n", b64);
            code = rio_cmd(&io, cmd, txt, sizeof(txt));
        } else if (ehlo_has(txt, "AUTH LOGIN")) {
            code = rio_cmd(&io, "AUTH LOGIN\r\n", txt, sizeof(txt));
            if (code == 334) { b64_encode((unsigned char*)user, strlen(user), b64, sizeof(b64)); snprintf(cmd, sizeof(cmd), "%s\r\n", b64); code = rio_cmd(&io, cmd, txt, sizeof(txt)); }
            if (code == 334) { b64_encode((unsigned char*)pass, strlen(pass), b64, sizeof(b64)); snprintf(cmd, sizeof(cmd), "%s\r\n", b64); code = rio_cmd(&io, cmd, txt, sizeof(txt)); }
        } else { snprintf(err, errsz, "mail relay: %s offers neither AUTH PLAIN nor AUTH LOGIN", host); goto fail_quiet; }
        memset(plain, 0, sizeof(plain));
        if (code != 235) goto fail;
    }
    step = "MAIL FROM";
    snprintf(cmd, sizeof(cmd), "MAIL FROM:<%s>\r\n", from);
    if ((code = rio_cmd(&io, cmd, txt, sizeof(txt))) != 250) goto fail;
    step = "RCPT TO";
    for (int i = 0; i < nr; i++) {
        snprintf(cmd, sizeof(cmd), "RCPT TO:<%.255s>\r\n", rcpt[i]);
        int c = rio_cmd(&io, cmd, txt, sizeof(txt));
        if (c < 0) { code = c; goto fail; }
        if (c == 250 || c == 251) ok_rcpt++;
        else if (!err[0]) snprintf(err, errsz, "%.120s refused: %.200s", rcpt[i], txt);
    }
    if (!ok_rcpt) { code = -2; goto fail; }
    step = "DATA";
    if ((code = rio_cmd(&io, "DATA\r\n", txt, sizeof(txt))) != 354) goto fail;
    {                                                   // righe con CRLF, "." iniziale raddoppiato
        JsonBuf d = {0};
        for (size_t i = start; i < n; ) {
            size_t l = 0;
            while (i + l < n && msg[i + l] != '\n') l++;
            size_t ll = l && msg[i + l - 1] == '\r' ? l - 1 : l;
            if (ll && msg[i] == '.') jb_raw(&d, ".", 1);
            jb_raw(&d, msg + i, ll);
            jb_raw(&d, "\r\n", 2);
            i += l + 1;
        }
        jb_raw(&d, ".\r\n", 3);
        bool sent = !d.oom && rio_send(&io, d.data, d.len);
        free(d.data);
        if (!sent) { code = -1; goto fail; }
    }
    if ((code = rio_reply(&io, txt, sizeof(txt))) != 250) goto fail;
    rio_cmd(&io, "QUIT\r\n", txt, sizeof(txt));
    tls_close(io.tls);
    sock_close(io.fd);
    free(msg);
    return ok_rcpt;
fail:
    if (code == -2) { if (!err[0]) snprintf(err, errsz, "mail relay: every recipient was refused"); }
    else if (code < 0) snprintf(err, errsz, "mail relay: %s closed the connection during %s", host, step);
    else { txt[strcspn(txt, "\n")] = '\0'; snprintf(err, errsz, "mail relay: %.100s answered %s with: %.200s", host, step, txt); }
fail_quiet:
    tls_close(io.tls);
    sock_close(io.fd);
    free(msg);
    return -1;
}

// ── controlli del messaggio (P4.14): solo locali, niente rete ───────────────────────────────────────

static void chk_issue(JsonBuf* o, int* n, const char* level, const char* code, const char* msg, const char* detail) {
    jb_printf(o, "%s{\"level\":\"%s\",\"check\":\"%s\",\"message\":", (*n)++ ? "," : "", level, code);
    jb_str(o, msg);
    if (detail && detail[0]) { jb_lit(o, ",\"detail\":"); jb_str(o, detail); }
    jb_lit(o, "}");
}

// valore dell'attributo name nel tag [t, te) (virgolette doppie, semplici o niente); &amp; diventa &
static bool html_attr(const char* t, const char* te, const char* name, char* out, size_t outsz) {
    size_t nl = strlen(name);
    out[0] = '\0';
    for (const char* p = t; p + nl < te; p++) {
        if (!isspace((unsigned char)p[-1]) || strncasecmp(p, name, nl)) continue;
        const char* q = p + nl;
        if (q < te && (isalnum((unsigned char)*q) || *q == '-' || *q == '_' || *q == ':')) continue;   // altro nome
        while (q < te && isspace((unsigned char)*q)) q++;
        if (q >= te || *q != '=') return true;             // attributo senza valore
        q++;
        while (q < te && isspace((unsigned char)*q)) q++;
        char quote = (q < te && (*q == '"' || *q == '\'')) ? *q++ : 0;
        size_t k = 0;
        while (q < te && (quote ? *q != quote : !isspace((unsigned char)*q) && *q != '>') && k + 1 < outsz) {
            if (*q == '&' && te - q >= 5 && !strncasecmp(q, "&amp;", 5)) { out[k++] = '&'; q += 5; continue; }
            out[k++] = *q++;
        }
        out[k] = '\0';
        while (k > 0 && isspace((unsigned char)out[k - 1])) out[--k] = '\0';
        return true;
    }
    return false;
}

// indirizzo che porta al computer di sviluppo: chi riceve la mail non lo raggiunge
static bool url_local(const char* u) {
    const char* h = strstr(u, "://");
    if (!h) return false;
    h += 3;
    const char* at = strpbrk(h, "@/?#");
    if (at && *at == '@') h = at + 1;
    char host[256];
    size_t hl = strcspn(h, ":/?#");
    if (hl >= sizeof(host)) return false;
    memcpy(host, h, hl);
    host[hl] = '\0';
    for (char* c = host; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (!strcmp(host, "localhost") || !strncmp(host, "127.", 4) || !strcmp(host, "[::1]") || !strcmp(host, "0.0.0.0") ||
        !strncmp(host, "10.", 3) || !strncmp(host, "192.168.", 8)) return true;
    if (!strncmp(host, "172.", 4)) { int b = atoi(host + 4); if (b >= 16 && b <= 31) return true; }
    static const char* const tld[] = { ".localhost", ".test", ".local", ".lan", ".internal", ".example", ".invalid" };
    for (size_t i = 0; i < sizeof(tld) / sizeof(tld[0]); i++) {
        size_t a = strlen(host), b = strlen(tld[i]);
        if (a > b && !strcmp(host + a - b, tld[i])) return true;
    }
    return false;
}

static void check_url(JsonBuf* o, int* n, const char* what, const char* u, int* nlocal, int* nhttp) {
    if (!u[0]) { chk_issue(o, n, "warning", "empty-url", what[0] == 'l' ? "A link with no address" : "An image with no address", NULL); return; }
    if (!strncasecmp(u, "javascript:", 11)) { chk_issue(o, n, "error", "javascript-url", "javascript: addresses do not work in mail clients", u); return; }
    if (!strncasecmp(u, "mailto:", 7) || !strncasecmp(u, "tel:", 4) || !strncasecmp(u, "cid:", 4) || !strncasecmp(u, "data:", 5)) return;
    if (u[0] == '#' && what[0] == 'l') { if (!u[1]) chk_issue(o, n, "warning", "empty-url", "A link that points to \"#\"", NULL); return; }
    if (!strstr(u, "://")) {
        chk_issue(o, n, "error", "relative-url", what[0] == 'l' ? "A relative link: it has no host in a mail client" : "A relative image address: it will not load in a mail client", u);
        return;
    }
    if (url_local(u)) {
        if ((*nlocal)++ < 20) chk_issue(o, n, "error", "local-url", "Points to your development machine or a test domain: the recipient cannot open it", u);
        return;
    }
    if (!strncasecmp(u, "http://", 7) && (*nhttp)++ < 20) chk_issue(o, n, "info", "http-url", "Plain http: some clients warn about it or block images", u);
}

static void mail_check(JsonBuf* o, const char* p, size_t n) {
    size_t body;
    size_t hl = head_end(p, n, &body);
    char from[512], subj[512], date[128], mid[256];
    hdr_get(p, hl, "From", from, sizeof(from));
    hdr_get(p, hl, "Subject", subj, sizeof(subj));
    hdr_get(p, hl, "Date", date, sizeof(date));
    hdr_get(p, hl, "Message-ID", mid, sizeof(mid));
    Mime mm;
    memset(&mm, 0, sizeof(mm));
    mime_walk(p, n, &mm, 0);
    int ni = 0, nlinks = 0, nimgs = 0, nlocal = 0, nhttp = 0, nalt = 0;
    jb_lit(o, "{\"ok\":true,\"issues\":[");
    if (!from[0]) chk_issue(o, &ni, "error", "no-from", "No From header: most servers refuse the message", NULL);
    if (!subj[0]) chk_issue(o, &ni, "warning", "no-subject", "No subject", NULL);
    if (!date[0]) chk_issue(o, &ni, "warning", "no-date", "No Date header: spam filters count it against the message", NULL);
    if (!mid[0]) chk_issue(o, &ni, "info", "no-message-id", "No Message-ID header (the first real server adds one)", NULL);
    if (n > 25u * 1024 * 1024) chk_issue(o, &ni, "error", "too-big", "Over 25 MB: Gmail and Outlook refuse it", NULL);
    else if (n > 10u * 1024 * 1024) chk_issue(o, &ni, "warning", "big", "Over 10 MB: some providers refuse it", NULL);
    if (mm.has_html && !mm.has_text) chk_issue(o, &ni, "warning", "no-text-part", "HTML only, no plain-text alternative: spam filters count it against the message", NULL);
    if (!mm.has_html && !mm.has_text && !mm.natt) chk_issue(o, &ni, "warning", "empty", "The message has no body", NULL);
    if (mm.has_html && mm.html.data) {
        const char* h = mm.html.data;
        const char* he = h + mm.html.len;
        if (mm.html.len > 102 * 1024) chk_issue(o, &ni, "warning", "gmail-clip", "HTML over 102 KB: Gmail cuts it and shows \"View entire message\"", NULL);
        bool script = false, form = false;
        char v[2048];
        for (const char* t = h; t < he; t++) {
            if (*t != '<') continue;
            const char* te = memchr(t, '>', (size_t)(he - t));
            if (!te) break;
            const char* nm = t + 1;
            size_t tl = 0;
            while (nm + tl < te && isalnum((unsigned char)nm[tl])) tl++;
            if (tl == 1 && !strncasecmp(nm, "a", 1)) {
                if (html_attr(nm + 1, te, "href", v, sizeof(v))) { nlinks++; check_url(o, &ni, "link", v, &nlocal, &nhttp); }
            } else if (tl == 3 && !strncasecmp(nm, "img", 3)) {
                nimgs++;
                if (html_attr(nm + 3, te, "src", v, sizeof(v))) check_url(o, &ni, "image", v, &nlocal, &nhttp);
                else chk_issue(o, &ni, "warning", "empty-url", "An image with no address", NULL);
                if (!html_attr(nm + 3, te, "alt", v, sizeof(v)) && nalt++ < 10)
                    chk_issue(o, &ni, "warning", "img-no-alt", "An image without alt text: shown as nothing while images are blocked", NULL);
            } else if (tl == 6 && !strncasecmp(nm, "script", 6)) script = true;
            else if (tl == 4 && !strncasecmp(nm, "form", 4)) form = true;
            t = te;
        }
        if (script) chk_issue(o, &ni, "error", "script", "<script> is removed by every mail client", NULL);
        if (form) chk_issue(o, &ni, "warning", "form", "<form> does not work in Gmail and Outlook", NULL);
    }
    if (mm.has_text && mm.text.data) {                         // indirizzi nel testo semplice
        const char* t = mm.text.data;
        const char* te = t + mm.text.len;
        char v[2048];
        for (const char* q = t; q < te; q++) {
            if ((te - q > 7 && !strncasecmp(q, "http://", 7)) || (te - q > 8 && !strncasecmp(q, "https://", 8))) {
                size_t k = 0;
                while (q < te && !isspace((unsigned char)*q) && *q != '>' && *q != '"' && *q != ')' && k + 1 < sizeof(v)) v[k++] = *q++;
                v[k] = '\0';
                if (url_local(v) && nlocal++ < 20) chk_issue(o, &ni, "error", "local-url", "Points to your development machine or a test domain: the recipient cannot open it", v);
            }
        }
    }
    jb_printf(o, "],\"links\":%d,\"images\":%d,\"size\":%llu}", nlinks, nimgs, (unsigned long long)n);
    mime_free(&mm);
}

int mail_web(MailStore* m, const char* method, const char* sub, const char* query, JsonBuf* out,
             const char** ctype, const char** extra_headers) {
    bool get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    bool del = !strcmp(method, "DELETE");
    *extra_headers = "Cache-Control: no-store\r\n";
    if (!sub[0]) { *extra_headers = "Location: /.segvault/mail/\r\n"; *ctype = "text/plain"; jb_lit(out, "moved\n"); return 301; }
    if (!strcmp(sub, "/")) {
        if (!get) return 405;
        *ctype = "text/html; charset=utf-8";
        jb_raw(out, MAIL_PAGE, sizeof(MAIL_PAGE) - 1);
        return 200;
    }
    *ctype = "application/json; charset=utf-8";
    if (!strcmp(sub, "/api/messages")) {
        if (del) {
            mx_lock(&m->mx);
            while (m->n > 0) remove_at(m, m->n - 1);
            mx_unlock(&m->mx);
            jb_lit(out, "{\"ok\":true}");
            return 200;
        }
        if (!get) return 405;
        // filtri per i test automatici: ?to=, ?from=, ?subject=, ?q= (sottostringhe), ?site= (la casella), ?limit=
        char to[256], from[256], subj[256], q[256], lim[16], site[64];
        query_val(query, "site", site, sizeof(site));
        query_val(query, "to", to, sizeof(to));
        query_val(query, "from", from, sizeof(from));
        query_val(query, "subject", subj, sizeof(subj));
        query_val(query, "q", q, sizeof(q));
        query_val(query, "limit", lim, sizeof(lim));
        int limit = lim[0] ? atoi(lim) : 0;
        mx_lock(&m->mx);
        jb_printf(out, "{\"total\":%d,\"messages\":[", m->n);
        int shown = 0;
        for (int i = m->n - 1; i >= 0 && (!limit || shown < limit); i--) {   // dal più recente
            const MailEnt* e = &m->v[i];
            if (!contains_ci(e->to, to) || !contains_ci(e->from, from) || !contains_ci(e->subject, subj)) continue;
            if (q[0] && !contains_ci(e->to, q) && !contains_ci(e->from, q) && !contains_ci(e->subject, q)) continue;
            if (site[0] && strcasecmp(e->site, site)) continue;
            if (shown++) jb_lit(out, ",");
            ent_json(out, e);
        }
        mx_unlock(&m->mx);
        jb_lit(out, "]}");
        return 200;
    }
    if (!strncmp(sub, "/api/messages/", 14)) {
        char* end;
        long id = strtol(sub + 14, &end, 10);
        bool latest = !strcmp(sub + 14, "latest");
        if (latest) {
            mx_lock(&m->mx);
            id = m->n ? m->v[m->n - 1].id : 0;
            mx_unlock(&m->mx);
        } else if (id > 0 && !strcmp(end, "/release")) {   // POST .../ID/release?to=a@x,b@y: a un server SMTP vero
            if (strcmp(method, "POST")) return 405;
            char to[2048], rerr[400] = "";
            query_val(query, "to", to, sizeof(to));
            int k = relay_message(m, id, to, rerr, sizeof(rerr));
            if (k < 0) {
                jb_lit(out, "{\"ok\":false,\"error\":");
                jb_str(out, rerr);
                jb_lit(out, "}");
                return strstr(rerr, "not found") ? 404 : strstr(rerr, "no mail relay") || strstr(rerr, "no valid") ? 400 : 502;
            }
            jb_printf(out, "{\"ok\":true,\"accepted\":%d", k);
            if (rerr[0]) { jb_lit(out, ",\"warning\":"); jb_str(out, rerr); }
            jb_lit(out, "}");
            return 200;
        } else if (id > 0 && !strcmp(end, "/check")) {     // GET .../ID/check: controlli locali (P4.14)
            if (!get) return 405;
            size_t n;
            char* p = load_msg(m, id, &n, NULL);
            if (!p) { jb_lit(out, "{\"ok\":false,\"error\":\"message not found\"}"); return 404; }
            mail_check(out, p, n);
            free(p);
            return 200;
        } else if (*end || id <= 0) return 404;
        if (del) {
            mx_lock(&m->mx);
            int i = find_idx(m, id);
            if (i >= 0) remove_at(m, i);
            mx_unlock(&m->mx);
            if (i < 0) { jb_lit(out, "{\"ok\":false,\"error\":\"message not found\"}"); return 404; }
            jb_lit(out, "{\"ok\":true}");
            return 200;
        }
        if (!get) return 405;
        size_t n;
        MailEnt e;
        char* p = load_msg(m, id, &n, &e);
        if (!p) { jb_lit(out, "{\"ok\":false,\"error\":\"message not found\"}"); return 404; }
        size_t body;
        size_t hl = head_end(p, n, &body);
        char cc[1024], date[128], mid[256];
        hdr_get(p, hl, "Cc", cc, sizeof(cc));
        hdr_get(p, hl, "Date", date, sizeof(date));
        hdr_get(p, hl, "Message-ID", mid, sizeof(mid));
        Mime mm;
        memset(&mm, 0, sizeof(mm));
        mime_walk(p, n, &mm, 0);
        ent_json(out, &e);
        out->len--;                                          // si riapre l'oggetto
        jb_lit(out, ",\"cc\":");
        jb_str(out, cc);
        jb_lit(out, ",\"date\":");
        jb_str(out, date);
        jb_lit(out, ",\"message_id\":");
        jb_str(out, mid);
        jb_lit(out, ",\"headers\":");
        jb_strn(out, p, hl);
        jb_lit(out, ",\"text\":");
        jb_strn(out, mm.text.data ? mm.text.data : "", mm.text.len);
        jb_lit(out, ",\"html\":");
        if (mm.has_html) jb_strn(out, mm.html.data ? mm.html.data : "", mm.html.len);
        else jb_lit(out, "null");
        jb_lit(out, ",\"attachments\":[");
        for (int i = 0; i < mm.natt; i++) {
            JsonBuf dec = {0};
            decode_body(&dec, mm.att[i].p, mm.att[i].n, mm.att[i].enc, NULL);
            jb_printf(out, "%s{\"name\":", i ? "," : "");
            jb_str(out, mm.att[i].name);
            jb_lit(out, ",\"type\":");
            jb_str(out, mm.att[i].ctype);
            jb_printf(out, ",\"size\":%llu}", (unsigned long long)dec.len);
            free(dec.data);
        }
        jb_lit(out, "]}");
        mime_free(&mm);
        free(p);
        return 200;
    }
    // /ID.eml, /ID.html, /ID/att/N
    char* end;
    long id = strtol(sub + 1, &end, 10);
    if (id <= 0 || !get) return id <= 0 ? 0 : 405;
    size_t n;
    char* p = load_msg(m, id, &n, NULL);
    if (!p) { *ctype = "text/plain; charset=utf-8"; jb_lit(out, "message not found\n"); return 404; }
    int st = 404;
    if (!strcmp(end, ".eml")) {
        *ctype = "message/rfc822";
        jb_raw(out, p, n);
        st = 200;
    } else {
        Mime mm;
        memset(&mm, 0, sizeof(mm));
        mime_walk(p, n, &mm, 0);
        if (!strcmp(end, ".html") && mm.has_html) {
            // l'HTML del messaggio gira in un iframe senza script né accesso alla pagina
            *ctype = "text/html; charset=utf-8";
            *extra_headers = "Cache-Control: no-store\r\nContent-Security-Policy: sandbox; default-src 'none'; "
                             "img-src data: http: https:; style-src 'unsafe-inline' http: https:; font-src data: http: https:\r\n";
            jb_raw(out, mm.html.data ? mm.html.data : "", mm.html.len);
            st = 200;
        } else if (!strncmp(end, "/att/", 5)) {
            int k = atoi(end + 5);
            if (k >= 0 && k < mm.natt) {
                decode_body(out, mm.att[k].p, mm.att[k].n, mm.att[k].enc, NULL);
                *ctype = "application/octet-stream";
                *extra_headers = "Cache-Control: no-store\r\nContent-Disposition: attachment\r\n";
                st = 200;
            }
        }
        mime_free(&mm);
        if (st == 404) { *ctype = "text/plain; charset=utf-8"; jb_lit(out, "not found\n"); }
    }
    free(p);
    return st;
}

// ── sendmail ────────────────────────────────────────────────────

// indirizzi di un'intestazione "Nome <a@b>, c@d" aggiunti a list
static void header_addrs(const char* v, char list[][256], int* n, int max) {
    const char* p = v;
    while (*p && *n < max) {
        const char* s = p;
        int depth = 0;
        bool q = false;
        while (*p && (q || depth || *p != ',')) {
            if (*p == '"') q = !q;
            else if (!q && *p == '<') depth++;
            else if (!q && *p == '>' && depth) depth--;
            p++;
        }
        char one[512];
        snprintf(one, sizeof(one), "%.*s", (int)(p - s), s);
        char* lt = strrchr(one, '<');
        char* addr = one;
        if (lt) { addr = lt + 1; char* gt = strchr(addr, '>'); if (gt) *gt = '\0'; }
        while (*addr == ' ' || *addr == '\t') addr++;
        size_t l = strlen(addr);
        while (l > 0 && (addr[l - 1] == ' ' || addr[l - 1] == '\t' || addr[l - 1] == '\r')) addr[--l] = '\0';
        if (l && strchr(addr, '@')) snprintf(list[(*n)++], 256, "%s", addr);
        if (*p == ',') p++;
    }
}

static bool smtp_expect(ml_sock fd, char* buf, size_t n, int code) {
    // risposta (anche su più righe "250-..."): si legge fino alla riga "NNN "
    size_t have = 0;
    for (;;) {
        int got = (int)recv(fd, buf + have, (int)(n - 1 - have), 0);
        if (got <= 0) return false;
        have += (size_t)got;
        buf[have] = '\0';
        for (char* line = buf; ; ) {                      // la riga "NNN testo" chiude la risposta
            char* e = strstr(line, "\r\n");
            if (!e) break;
            if (e - line >= 3 && (e - line == 3 || line[3] == ' ')) return atoi(line) == code;
            line = e + 2;
        }
        if (have >= n - 1) return false;
    }
}

int mail_sendmail_main(int port, int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    static char rcpt[MAX_RCPT][256];
    int nrcpt = 0;
    char from[256] = "";
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "-f") && i + 1 < argc) snprintf(from, sizeof(from), "%s", argv[++i]);
        else if (!strncmp(a, "-f", 2) && a[2]) snprintf(from, sizeof(from), "%s", a + 2);
        else if (a[0] != '-' && strchr(a, '@') && nrcpt < MAX_RCPT) snprintf(rcpt[nrcpt++], 256, "%s", a);
    }
    JsonBuf msg = {0};
    char chunk[65536];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), stdin)) > 0 && msg.len < MAIL_MAX_SIZE) jb_raw(&msg, chunk, got);
    if (!msg.data) { fprintf(stderr, "sendmail: empty message\n"); return 64; }
    size_t body;
    size_t hl = head_end(msg.data, msg.len, &body);
    if (!nrcpt) {                                    // come "sendmail -t": i destinatari dalle intestazioni
        static const char* const H[] = { "To", "Cc", "Bcc" };
        for (int k = 0; k < 3; k++) {
            JsonBuf v = {0};
            if (hdr_raw(msg.data, hl, H[k], &v) && v.data) header_addrs(v.data, rcpt, &nrcpt, MAX_RCPT);
            free(v.data);
        }
    }
    if (!from[0]) {
        JsonBuf v = {0};
        char one[1][256];
        int n1 = 0;
        if (hdr_raw(msg.data, hl, "From", &v) && v.data) header_addrs(v.data, one, &n1, 1);
        free(v.data);
        snprintf(from, sizeof(from), "%s", n1 ? one[0] : "php@localhost");
    }
    if (!nrcpt) { fprintf(stderr, "sendmail: no recipients\n"); free(msg.data); return 64; }

    ml_sock fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd == BAD_SOCK || connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
        fprintf(stderr, "sendmail: SegVault mail catcher not reachable on port %d\n", port);
        free(msg.data);
        return 75;
    }
    char buf[4096];
    bool ok = smtp_expect(fd, buf, sizeof(buf), 220) && reply(fd, "EHLO localhost\r\n") && smtp_expect(fd, buf, sizeof(buf), 250);
    if (ok) { snprintf(buf, sizeof(buf), "MAIL FROM:<%s>\r\n", from); ok = reply(fd, buf) && smtp_expect(fd, buf, sizeof(buf), 250); }
    for (int i = 0; ok && i < nrcpt; i++) {
        snprintf(buf, sizeof(buf), "RCPT TO:<%.255s>\r\n", rcpt[i]);
        ok = reply(fd, buf) && smtp_expect(fd, buf, sizeof(buf), 250);
    }
    ok = ok && reply(fd, "DATA\r\n") && smtp_expect(fd, buf, sizeof(buf), 354);
    if (ok) {
        // righe con CRLF, "." iniziale raddoppiato, Bcc tolto (resta solo nella busta)
        JsonBuf o = {0};
        bool in_head = true, skip_cont = false;
        // la cartella dello script (php-cgi vi si sposta prima di eseguirlo): il server ne ricava la casella del sito
        char cwd[1024];
#ifdef _WIN32
        if (_getcwd(cwd, sizeof(cwd)) && !strpbrk(cwd, "\r\n")) jb_printf(&o, "X-SegVault-Dir: %s\r\n", cwd);
#else
        if (getcwd(cwd, sizeof(cwd)) && !strpbrk(cwd, "\r\n")) jb_printf(&o, "X-SegVault-Dir: %s\r\n", cwd);
#endif
        for (size_t i = 0; i < msg.len; ) {
            size_t e = i;
            while (e < msg.len && msg.data[e] != '\n') e++;
            size_t l = e - i;
            if (l && msg.data[i + l - 1] == '\r') l--;
            const char* line = msg.data + i;
            if (in_head && l == 0) in_head = false;
            bool drop = false;
            if (in_head) {
                if (skip_cont && (line[0] == ' ' || line[0] == '\t')) drop = true;
                else { skip_cont = l > 4 && !strncasecmp(line, "Bcc:", 4); drop = skip_cont; }
            }
            if (!drop) {
                if (l && line[0] == '.') jb_lit(&o, ".");
                jb_raw(&o, line, l);
                jb_lit(&o, "\r\n");
            }
            i = e + 1;
        }
        jb_lit(&o, ".\r\n");
        ok = !o.oom && ml_send(fd, o.data, o.len) && smtp_expect(fd, buf, sizeof(buf), 250);
        free(o.data);
    }
    reply(fd, "QUIT\r\n");
    sock_close(fd);
    free(msg.data);
    if (!ok) { fprintf(stderr, "sendmail: the mail catcher refused the message\n"); return 75; }
    return 0;
}
