/*
SCOPO: Redis compatibile (vedi resp.h, P4.11).
*/
#include "resp.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <windows.h>
  typedef CRITICAL_SECTION rs_mutex;
  typedef CONDITION_VARIABLE rs_cond;
  static void rm_init(rs_mutex* m)   { InitializeCriticalSection(m); }
  static void rm_lock(rs_mutex* m)   { EnterCriticalSection(m); }
  static void rm_unlock(rs_mutex* m) { LeaveCriticalSection(m); }
  static void rm_free(rs_mutex* m)   { DeleteCriticalSection(m); }
  static void rc_init(rs_cond* c)    { InitializeConditionVariable(c); }
  static void rc_free(rs_cond* c)    { (void)c; }
  static void rc_wait_ms(rs_cond* c, rs_mutex* m, int ms) { SleepConditionVariableCS(c, m, (DWORD)ms); }
  static void rc_broadcast(rs_cond* c) { WakeAllConditionVariable(c); }
  static long long rs_now(void) {                      // ms dall'epoca (le scadenze di EXPIREAT sono assolute)
      FILETIME ft; GetSystemTimeAsFileTime(&ft);
      unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
      return (long long)(t / 10000ULL - 11644473600000ULL);
  }
  #define RS_SEND_FLAGS 0
  #define rs_close closesocket
#else
  #include <pthread.h>
  #include <sys/socket.h>
  #include <sys/select.h>
  #include <unistd.h>
  typedef pthread_mutex_t rs_mutex;
  typedef pthread_cond_t rs_cond;
  static void rm_init(rs_mutex* m)   { pthread_mutex_init(m, NULL); }
  static void rm_lock(rs_mutex* m)   { pthread_mutex_lock(m); }
  static void rm_unlock(rs_mutex* m) { pthread_mutex_unlock(m); }
  static void rm_free(rs_mutex* m)   { pthread_mutex_destroy(m); }
  static void rc_init(rs_cond* c)    { pthread_cond_init(c, NULL); }
  static void rc_free(rs_cond* c)    { pthread_cond_destroy(c); }
  static void rc_wait_ms(rs_cond* c, rs_mutex* m, int ms) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += ms / 1000;
      ts.tv_nsec += (long)(ms % 1000) * 1000000L;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(c, m, &ts);
  }
  static void rc_broadcast(rs_cond* c) { pthread_cond_broadcast(c); }
  static long long rs_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
  #define RS_SEND_FLAGS MSG_NOSIGNAL
  #define rs_close close
#endif
// scadenza assoluta in ms da v (secondi se sec, relativa a ora se rel); false se va in overflow, come Redis
static bool exp_at(long long v, bool sec, bool rel, long long* at) {
    if (sec && __builtin_mul_overflow(v, 1000LL, &v)) return false;
    if (!rel) { *at = v; return true; }
    return !__builtin_add_overflow(v, rs_now(), at);
}

#define NDB        16
#define MAX_BULK   (64u << 20)      // un argomento (Redis: 512 MB; qui basta per una cache di sviluppo)
#define MAX_ARGS   (1 << 20)

// ── dizionario: chiave binaria -> valore (catene, raddoppia oltre 1 elemento per secchio) ──

typedef struct DNode { struct DNode* next; uint64_t h; size_t kl; void* v; char k[]; } DNode;
typedef struct { DNode** b; size_t nb, n; } Dict;

static uint64_t hsh(const char* k, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)k[i]; h *= 1099511628211ULL; }
    return h;
}
static DNode* d_find(const Dict* d, const char* k, size_t kl) {
    if (!d->nb) return NULL;
    uint64_t h = hsh(k, kl);
    for (DNode* x = d->b[h & (d->nb - 1)]; x; x = x->next) if (x->h == h && x->kl == kl && !memcmp(x->k, k, kl)) return x;
    return NULL;
}
static bool d_grow(Dict* d) {
    size_t nb = d->nb ? d->nb * 2 : 16;
    DNode** b = calloc(nb, sizeof(DNode*));
    if (!b) return false;
    for (size_t i = 0; i < d->nb; i++)
        for (DNode* x = d->b[i]; x; ) { DNode* nx = x->next; x->next = b[x->h & (nb - 1)]; b[x->h & (nb - 1)] = x; x = nx; }
    free(d->b);
    d->b = b;
    d->nb = nb;
    return true;
}
// inserisce (la chiave non deve esserci); NULL se manca la memoria
static DNode* d_add(Dict* d, const char* k, size_t kl, void* v) {
    if (d->n >= d->nb && !d_grow(d) && !d->nb) return NULL;
    DNode* x = malloc(sizeof(DNode) + kl + 1);
    if (!x) return NULL;
    x->h = hsh(k, kl);
    x->kl = kl;
    x->v = v;
    memcpy(x->k, k, kl);
    x->k[kl] = '\0';
    x->next = d->b[x->h & (d->nb - 1)];
    d->b[x->h & (d->nb - 1)] = x;
    d->n++;
    return x;
}
// toglie e ritorna il valore (NULL se non c'era); *found
static void* d_del(Dict* d, const char* k, size_t kl, bool* found) {
    *found = false;
    if (!d->nb) return NULL;
    uint64_t h = hsh(k, kl);
    for (DNode** pp = &d->b[h & (d->nb - 1)]; *pp; pp = &(*pp)->next) {
        DNode* x = *pp;
        if (x->h == h && x->kl == kl && !memcmp(x->k, k, kl)) {
            *pp = x->next;
            void* v = x->v;
            free(x);
            d->n--;
            *found = true;
            return v;
        }
    }
    return NULL;
}

// ── valori ──

enum { T_STR, T_HASH, T_LIST, T_SET, T_ZSET };
static const char* const TNAME[] = { "string", "hash", "list", "set", "zset" };
typedef struct { char* p; size_t n; } Bstr;
typedef struct {
    int       type;
    long long exp;          // ms dall'epoca, 0 = senza scadenza
    uint64_t  ver;          // cresce a ogni modifica (WATCH)
    Bstr      s;            // T_STR
    Dict      d;            // T_HASH (campo -> Bstr*), T_SET (membro -> NULL), T_ZSET (membro -> double*)
    Bstr*     l; size_t lh, ln, lc;   // T_LIST: coda circolare
} Obj;

typedef struct Conn Conn;
typedef struct { Conn* c; char* ch; size_t chl; bool pattern; } Sub;

struct RespStore {
    rs_mutex  mx;
    rs_cond   cv;           // liste cambiate (BLPOP / BRPOP)
    Dict      db[NDB];
    long long bytes, max;
    uint64_t  ver;
    Sub*      subs;
    int       nsubs, csubs;
    long long cmds, hits, misses, conns;
    long long started;
    size_t    sweep[NDB];   // secchio da cui riprende la pulizia delle chiavi scadute
};

static void bs_free(Bstr* b) { if (b) free(b->p); }
static Bstr* bs_new(const char* p, size_t n) {
    Bstr* b = malloc(sizeof(Bstr));
    if (!b) return NULL;
    b->p = malloc(n + 1);
    if (!b->p) { free(b); return NULL; }
    memcpy(b->p, p, n);
    b->p[n] = '\0';
    b->n = n;
    return b;
}

static long long obj_size(const Obj* o) {            // memoria stimata (strutture comprese)
    long long b = 64;
    switch (o->type) {
    case T_STR: b += (long long)o->s.n; break;
    case T_LIST: for (size_t i = 0; i < o->ln; i++) b += 24 + (long long)o->l[(o->lh + i) % o->lc].n; break;
    default:
        for (size_t i = 0; i < o->d.nb; i++)
            for (DNode* x = o->d.b[i]; x; x = x->next) {
                b += 48 + (long long)x->kl;
                if (o->type == T_HASH && x->v) b += 16 + (long long)((Bstr*)x->v)->n;
                if (o->type == T_ZSET) b += 8;
            }
    }
    return b;
}
static void obj_free(Obj* o) {
    if (!o) return;
    if (o->type == T_STR) free(o->s.p);
    else if (o->type == T_LIST) { for (size_t i = 0; i < o->ln; i++) free(o->l[(o->lh + i) % o->lc].p); free(o->l); }
    else {
        for (size_t i = 0; i < o->d.nb; i++)
            for (DNode* x = o->d.b[i]; x; ) {
                DNode* nx = x->next;
                if (o->type == T_HASH) { bs_free(x->v); free(x->v); }
                else if (o->type == T_ZSET) free(x->v);
                free(x);
                x = nx;
            }
        free(o->d.b);
    }
    free(o);
}

// ── connessione e risposte ──

typedef struct { char** a; size_t* l; int n; } Cmd;     // argomenti (binari)

struct Conn {
    RespStore* r;
    resp_sock  fd;
    atomic_int* stop;
    int        db;
    bool       quit, multi, multi_err, subscribed;
    Cmd*       queue; int nq, cq;                      // MULTI
    struct { int db; char* k; size_t kl; uint64_t ver; } watch[32];
    int        nwatch;
    bool       watch_overflow;
    char*      out; size_t on, oc;                     // risposta in costruzione
    rs_mutex   wmx;                                    // scritture sul socket (anche da PUBLISH di altri)
    int        nsub;                                   // canali / modelli sottoscritti
};

static void o_raw(Conn* c, const char* p, size_t n) {
    if (c->on + n > c->oc) {
        size_t nc = c->oc ? c->oc * 2 : 4096;
        while (nc < c->on + n) nc *= 2;
        char* no = realloc(c->out, nc);
        if (!no) return;                               // (risposta tagliata: il client se ne accorge)
        c->out = no;
        c->oc = nc;
    }
    memcpy(c->out + c->on, p, n);
    c->on += n;
}
static void o_fmt(Conn* c, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void o_fmt(Conn* c, const char* fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0) o_raw(c, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
}
static void o_ok(Conn* c) { o_raw(c, "+OK\r\n", 5); }
static void o_err(Conn* c, const char* m) { o_fmt(c, "-%s\r\n", m); }
static void o_int(Conn* c, long long v) { o_fmt(c, ":%lld\r\n", v); }
static void o_nil(Conn* c) { o_raw(c, "$-1\r\n", 5); }
static void o_arr(Conn* c, long long n) { o_fmt(c, "*%lld\r\n", n); }
static void o_bulk(Conn* c, const char* p, size_t n) { o_fmt(c, "$%llu\r\n", (unsigned long long)n); o_raw(c, p, n); o_raw(c, "\r\n", 2); }
static void o_str(Conn* c, const char* s) { o_bulk(c, s, strlen(s)); }
static void o_dbl(Conn* c, double d) {
    char b[64];
    if (d == floor(d) && fabs(d) < 1e17) snprintf(b, sizeof(b), "%.0f", d);
    else snprintf(b, sizeof(b), "%.17g", d);
    o_str(c, b);
}
static const char* E_TYPE = "WRONGTYPE Operation against a key holding the wrong kind of value";
static const char* E_INT = "ERR value is not an integer or out of range";
static const char* E_SYNTAX = "ERR syntax error";
static const char* E_OOM = "OOM command not allowed when used memory > 'maxmemory'";

static bool send_all_fd(resp_sock fd, const char* p, size_t n) {
    while (n > 0) {
        int w = (int)send(fd, p, (int)(n > (1u << 30) ? (1u << 30) : n), RS_SEND_FLAGS);
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}
static bool flush_out(Conn* c) {
    if (!c->on) return true;
    rm_lock(&c->wmx);
    bool ok = send_all_fd(c->fd, c->out, c->on);
    rm_unlock(&c->wmx);
    c->on = 0;
    return ok;
}

// ── chiavi ──

static bool num_ll(const char* s, size_t n, long long* out) {
    if (!n || n > 20) return false;
    char b[24];
    memcpy(b, s, n);
    b[n] = '\0';
    char* e;
    errno = 0;
    long long v = strtoll(b, &e, 10);
    if (*e || errno || (b[0] == '+') || (b[0] == '0' && n > 1) || (b[0] == '-' && (n == 1 || b[1] == '0'))) return false;
    *out = v;
    return true;
}
static bool num_dbl(const char* s, size_t n, double* out) {
    if (!n || n > 60) return false;
    char b[64];
    memcpy(b, s, n);
    b[n] = '\0';
    if (!strcasecmp(b, "+inf") || !strcasecmp(b, "inf")) { *out = INFINITY; return true; }
    if (!strcasecmp(b, "-inf")) { *out = -INFINITY; return true; }
    char* e;
    errno = 0;
    double v = strtod(b, &e);
    if (*e || errno || isnan(v)) return false;
    *out = v;
    return true;
}

static void key_drop(RespStore* r, int db, DNode* x) {
    Obj* o = x->v;
    r->bytes -= obj_size(o) + (long long)x->kl;
    bool f;
    void* v = d_del(&r->db[db], x->k, x->kl, &f);
    obj_free(v);
}
// la chiave (NULL se manca o è scaduta: in quel caso la toglie)
static DNode* key_get(RespStore* r, int db, const char* k, size_t kl) {
    DNode* x = d_find(&r->db[db], k, kl);
    if (x && ((Obj*)x->v)->exp && ((Obj*)x->v)->exp <= rs_now()) { key_drop(r, db, x); r->ver++; return NULL; }
    return x;
}
static Obj* key_new(RespStore* r, int db, const char* k, size_t kl, int type) {
    Obj* o = calloc(1, sizeof(Obj));
    if (!o) return NULL;
    o->type = type;
    o->ver = ++r->ver;
    if (!d_add(&r->db[db], k, kl, o)) { free(o); return NULL; }
    r->bytes += 64 + (long long)kl;
    return o;
}
static void touched(RespStore* r, Obj* o) { o->ver = ++r->ver; }
// pulizia graduale delle chiavi scadute: qualche secchio a ogni comando, a rotazione
static void sweep(RespStore* r, int db) {
    Dict* d = &r->db[db];
    if (!d->nb) return;
    long long now = rs_now();
    for (int k = 0; k < 8; k++) {
        size_t i = r->sweep[db]++ & (d->nb - 1);
        for (DNode* x = d->b[i]; x; ) {
            DNode* nx = x->next;
            if (((Obj*)x->v)->exp && ((Obj*)x->v)->exp <= now) key_drop(r, db, x);
            x = nx;
        }
    }
}

// modello glob di Redis (* ? [abc] [^a] [a-z] \x)
static bool glob(const char* p, size_t pl, const char* s, size_t sl, bool nocase) {
    while (pl) {
        switch (*p) {
        case '*':
            while (pl > 1 && p[1] == '*') { p++; pl--; }
            if (pl == 1) return true;
            for (size_t i = 0; i <= sl; i++) if (glob(p + 1, pl - 1, s + i, sl - i, nocase)) return true;
            return false;
        case '?':
            if (!sl) return false;
            s++; sl--; break;
        case '[': {
            if (!sl) return false;
            p++; pl--;
            bool neg = pl && *p == '^', match = false;
            if (neg) { p++; pl--; }
            while (pl && *p != ']') {
                if (*p == '\\' && pl >= 2) { p++; pl--; if (*p == *s) match = true; }
                else if (pl >= 3 && p[1] == '-') {
                    char a = p[0], b = p[2];
                    if (a > b) { char t = a; a = b; b = t; }
                    if (*s >= a && *s <= b) match = true;
                    p += 2; pl -= 2;
                } else if (nocase ? tolower((unsigned char)*p) == tolower((unsigned char)*s) : *p == *s) match = true;
                p++; pl--;
            }
            if (pl) { p++; pl--; }                     // ]
            if (neg) match = !match;
            if (!match) return false;
            s++; sl--;
            continue;
        }
        case '\\':
            if (pl >= 2) { p++; pl--; }
            /* fallthrough */
        default:
            if (!sl || (nocase ? tolower((unsigned char)*p) != tolower((unsigned char)*s) : *p != *s)) return false;
            s++; sl--;
        }
        p++; pl--;
    }
    return sl == 0;
}

// ── liste ──

static bool l_reserve(Obj* o) {
    if (o->ln < o->lc) return true;
    size_t nc = o->lc ? o->lc * 2 : 8;
    Bstr* nl = malloc(sizeof(Bstr) * nc);
    if (!nl) return false;
    for (size_t i = 0; i < o->ln; i++) nl[i] = o->l[(o->lh + i) % o->lc];
    free(o->l);
    o->l = nl;
    o->lc = nc;
    o->lh = 0;
    return true;
}
static bool l_push(Obj* o, const char* p, size_t n, bool left) {
    if (!l_reserve(o)) return false;
    Bstr b = { malloc(n + 1), n };
    if (!b.p) return false;
    memcpy(b.p, p, n);
    b.p[n] = '\0';
    if (left) { o->lh = (o->lh + o->lc - 1) % o->lc; o->l[o->lh] = b; }
    else o->l[(o->lh + o->ln) % o->lc] = b;
    o->ln++;
    return true;
}
static Bstr l_pop(Obj* o, bool left) {
    Bstr b;
    if (left) { b = o->l[o->lh]; o->lh = (o->lh + 1) % o->lc; }
    else b = o->l[(o->lh + o->ln - 1) % o->lc];
    o->ln--;
    return b;
}
static Bstr* l_at(Obj* o, long long i) { return &o->l[(o->lh + (size_t)i) % o->lc]; }

// ── insiemi ordinati: membri e punteggi (ordinati a richiesta) ──

typedef struct { const char* m; size_t ml; double sc; } ZItem;
static int z_cmp(const void* a, const void* b) {
    const ZItem* x = a, *y = b;
    if (x->sc != y->sc) return x->sc < y->sc ? -1 : 1;
    size_t n = x->ml < y->ml ? x->ml : y->ml;
    int c = memcmp(x->m, y->m, n);
    return c ? c : (x->ml < y->ml ? -1 : x->ml > y->ml);
}
static ZItem* z_sorted(Obj* o, size_t* n) {
    *n = o->d.n;
    ZItem* v = malloc(sizeof(ZItem) * (o->d.n ? o->d.n : 1));
    if (!v) { *n = 0; return NULL; }
    size_t k = 0;
    for (size_t i = 0; i < o->d.nb; i++)
        for (DNode* x = o->d.b[i]; x; x = x->next) { v[k].m = x->k; v[k].ml = x->kl; v[k].sc = *(double*)x->v; k++; }
    qsort(v, k, sizeof(ZItem), z_cmp);
    return v;
}
// "(1.5" esclusivo, "-inf", "+inf"
static bool z_bound(const char* s, size_t n, double* v, bool* excl) {
    *excl = n && s[0] == '(';
    if (*excl) { s++; n--; }
    return num_dbl(s, n, v);
}

// ── esecuzione dei comandi ──

#define A(i) c->cur->a[i], c->cur->l[i]
#define IS(i, w) (c->cur->l[i] == sizeof(w) - 1 && !strncasecmp(c->cur->a[i], w, sizeof(w) - 1))

static bool mem_ok(RespStore* r) { return r->bytes <= r->max; }

static void pub_send(RespStore* r, const char* ch, size_t chl, const char* msg, size_t ml);

// ── un comando, una funzione (CR-M6: prima tutti dentro run, 834 righe) ──

#define NAME(w) (nl == sizeof(w) - 1 && !strncasecmp(name, w, sizeof(w) - 1))
#define ARGC(min) if (argc < (min)) { o_fmt(o, "-ERR wrong number of arguments for '%.*s' command\r\n", (int)(nl < 40 ? nl : 40), name); return; }

static void rc_ping(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    int argc = cmd->n;
    Conn* o = conn;
    if (argc > 1) o_bulk(o, A(1)); else o_raw(o, "+PONG\r\n", 7); return;
}

static void rc_echo(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2); o_bulk(o, A(1)); return;
}

static void rc_auth(Conn* conn, const Cmd* cmd) {
    Conn* o = conn;
    o_ok(o); return; // (solo 127.0.0.1: qualsiasi password)
}

// solo RESP2: a HELLO 3 la risposta standard di chi non ha RESP3
static void rc_hello(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    int argc = cmd->n;
    Conn* o = conn;
    long long pv = 2;
    if (argc > 1 && (!num_ll(A(1), &pv) || pv != 2)) { o_err(o, "NOPROTO unsupported protocol version"); return; }
    o_arr(o, 14);
    o_str(o, "server"); o_str(o, "redis"); o_str(o, "version"); o_str(o, "7.2.0"); o_str(o, "proto"); o_int(o, 2);
    o_str(o, "id"); o_int(o, (long long)(intptr_t)o & 0x7fffffff); o_str(o, "mode"); o_str(o, "standalone");
    o_str(o, "role"); o_str(o, "master"); o_str(o, "modules"); o_arr(o, 0);
    return;
}

static void rc_quit(Conn* conn, const Cmd* cmd) {
    Conn* o = conn;
    o_ok(o); o->quit = true; return;
}

static void rc_client(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    if (IS(1, "GETNAME")) o_nil(o);
    else if (IS(1, "ID")) o_int(o, (long long)(intptr_t)o & 0x7fffffff);
    else if (IS(1, "LIST") || IS(1, "INFO")) o_str(o, "id=1 addr=127.0.0.1 db=0 name= cmd=client\n");
    else o_ok(o);                                  // SETNAME, SETINFO, NO-EVICT, ...
    return;
}

static void rc_info(Conn* conn, const Cmd* cmd) {
    RespStore* r = conn->r;
    Conn* o = conn;
    char b[1400];
    long long keys = 0;
    for (int i = 0; i < NDB; i++) keys += (long long)r->db[i].n;
    int n = snprintf(b, sizeof(b),
                     "# Server\r\nredis_version:7.2.0\r\nredis_mode:standalone\r\nos:SegVault\r\nsegvault:1\r\nuptime_in_seconds:%lld\r\n"
                     "# Clients\r\nconnected_clients:%lld\r\n# Memory\r\nused_memory:%lld\r\nmaxmemory:%lld\r\nmaxmemory_policy:noeviction\r\n"
                     "# Persistence\r\nloading:0\r\nrdb_bgsave_in_progress:0\r\n# Stats\r\ntotal_commands_processed:%lld\r\nkeyspace_hits:%lld\r\n"
                     "keyspace_misses:%lld\r\n# Replication\r\nrole:master\r\nconnected_slaves:0\r\n# Keyspace\r\n",
                     (rs_now() - r->started) / 1000, r->conns, r->bytes, r->max, r->cmds, r->hits, r->misses);
    for (int i = 0; i < NDB && n > 0 && (size_t)n < sizeof(b); i++)
        if (r->db[i].n) n += snprintf(b + n, sizeof(b) - (size_t)n, "db%d:keys=%llu,expires=0,avg_ttl=0\r\n", i, (unsigned long long)r->db[i].n);
    (void)keys;
    o_bulk(o, b, n > 0 && (size_t)n < sizeof(b) ? (size_t)n : 0);
    return;
}

static void rc_dbsize(Conn* conn, const Cmd* cmd) {
    RespStore* r = conn->r;
    Conn* o = conn;
    o_int(o, (long long)r->db[o->db].n); return;
}

static void rc_time(Conn* conn, const Cmd* cmd) {
    Conn* o = conn;
    long long t = rs_now(); char a[24], b2[24]; snprintf(a, sizeof(a), "%lld", t / 1000); snprintf(b2, sizeof(b2), "%lld", (t % 1000) * 1000); o_arr(o, 2); o_str(o, a); o_str(o, b2); return;
}

static void rc_command(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    int argc = cmd->n;
    Conn* o = conn;
    if (argc > 1 && IS(1, "COUNT")) o_int(o, 0); else o_arr(o, 0); return;
}

static void rc_config(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    if (argc >= 3 && IS(1, "GET")) {
        if (glob(A(2), "maxmemory", 9, true)) { char b[24]; snprintf(b, sizeof(b), "%lld", r->max); o_arr(o, 2); o_str(o, "maxmemory"); o_str(o, b); }
        else if (glob(A(2), "databases", 9, true)) { o_arr(o, 2); o_str(o, "databases"); o_str(o, "16"); }
        else o_arr(o, 0);
    } else o_ok(o);
    return;
}

static void rc_flushdb(Conn* conn, const Cmd* cmd) {
    RespStore* r = conn->r;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    for (int i = 0; i < NDB; i++) {
        if (NAME("FLUSHDB") && i != o->db) continue;
        Dict* d = &r->db[i];
        for (size_t b = 0; b < d->nb; b++)
            for (DNode* x = d->b[b]; x; ) { DNode* nx = x->next; r->bytes -= obj_size(x->v) + (long long)x->kl; obj_free(x->v); free(x); x = nx; }
        free(d->b);
        memset(d, 0, sizeof(*d));
    }
    r->ver++;
    o_ok(o);
    return;
}

static void rc_eval(Conn* conn, const Cmd* cmd) {
    Conn* o = conn;
    o_err(o, "ERR Lua scripting is not available in SegVault's Redis (for Laravel queues use QUEUE_CONNECTION=database)");
    return;
}

// ── pub/sub ──
static void rc_publish(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(3);
    int n = 0;
    for (int i = 0; i < r->nsubs; i++)
        if (r->subs[i].pattern ? glob(r->subs[i].ch, r->subs[i].chl, A(1), false)
                               : (r->subs[i].chl == cmd->l[1] && !memcmp(r->subs[i].ch, cmd->a[1], cmd->l[1]))) n++;
    pub_send(r, A(1), A(2));
    o_int(o, n);
    return;
}

static void rc_subscribe(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    bool pat = NAME("PSUBSCRIBE");
    for (int i = 1; i < argc; i++) {
        if (r->nsubs == r->csubs) {
            int nc = r->csubs ? r->csubs * 2 : 16;
            Sub* ns = realloc(r->subs, sizeof(Sub) * (size_t)nc);
            if (!ns) break;
            r->subs = ns;
            r->csubs = nc;
        }
        Sub* sb = &r->subs[r->nsubs];
        sb->ch = malloc(cmd->l[i] + 1);
        if (!sb->ch) break;
        memcpy(sb->ch, cmd->a[i], cmd->l[i]);
        sb->chl = cmd->l[i];
        sb->c = o;
        sb->pattern = pat;
        r->nsubs++;
        o->nsub++;
        o->subscribed = true;
        o_arr(o, 3); o_str(o, pat ? "psubscribe" : "subscribe"); o_bulk(o, A(i)); o_int(o, o->nsub);
    }
    return;
}

static void rc_unsubscribe(Conn* conn, const Cmd* cmd) {
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    bool pat = NAME("PUNSUBSCRIBE");
    int sent = 0;
    for (int i = 0; i < r->nsubs; ) {
        Sub* sb = &r->subs[i];
        bool hit = sb->c == o && sb->pattern == pat;
        if (hit && argc > 1) { hit = false; for (int k = 1; k < argc; k++) if (sb->chl == cmd->l[k] && !memcmp(sb->ch, cmd->a[k], sb->chl)) hit = true; }
        if (!hit) { i++; continue; }
        o->nsub--;
        o_arr(o, 3); o_str(o, pat ? "punsubscribe" : "unsubscribe"); o_bulk(o, sb->ch, sb->chl); o_int(o, o->nsub);
        free(sb->ch);
        r->subs[i] = r->subs[--r->nsubs];
        sent++;
    }
    if (!sent) { o_arr(o, 3); o_str(o, pat ? "punsubscribe" : "unsubscribe"); o_nil(o); o_int(o, o->nsub); }
    if (!o->nsub) o->subscribed = false;
    return;
}

// ── chiavi ──
static void rc_del(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    long long n = 0;
    for (int i = 1; i < argc; i++) { DNode* x = key_get(r, o->db, A(i)); if (x) { key_drop(r, o->db, x); n++; } }
    if (n) r->ver++;
    o_int(o, n);
    return;
}

static void rc_exists(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2); long long n = 0; for (int i = 1; i < argc; i++) if (key_get(r, o->db, A(i))) n++; o_int(o, n); return;
}

static void rc_type(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2); DNode* x = key_get(r, o->db, A(1)); o_fmt(o, "+%s\r\n", x ? TNAME[((Obj*)x->v)->type] : "none"); return;
}

static void rc_expire(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(3);
    long long v;
    if (!num_ll(A(2), &v)) { o_err(o, E_INT); return; }
    DNode* x = key_get(r, o->db, A(1));
    if (!x) { o_int(o, 0); return; }
    long long at;
    if (!exp_at(v, NAME("EXPIRE") || NAME("EXPIREAT"), NAME("EXPIRE") || NAME("PEXPIRE"), &at)) { o_err(o, "ERR invalid expire time in 'expire' command"); return; }
    Obj* ob = x->v;
    if (argc > 3 && ((IS(3, "NX") && ob->exp) || (IS(3, "XX") && !ob->exp) || (IS(3, "GT") && (!ob->exp || at <= ob->exp)) ||
                     (IS(3, "LT") && ob->exp && at >= ob->exp))) { o_int(o, 0); return; }
    if (at <= rs_now()) { key_drop(r, o->db, x); r->ver++; o_int(o, 1); return; }
    ob->exp = at;
    touched(r, ob);
    o_int(o, 1);
    return;
}

static void rc_ttl(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    DNode* x = key_get(r, o->db, A(1));
    if (!x) { o_int(o, -2); return; }
    long long e = ((Obj*)x->v)->exp;
    if (!e) { o_int(o, -1); return; }
    long long left = e - rs_now();
    o_int(o, NAME("TTL") ? (left + 999) / 1000 : left);
    return;
}

static void rc_persist(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2); DNode* x = key_get(r, o->db, A(1)); Obj* ob = x ? x->v : NULL; o_int(o, ob && ob->exp ? (ob->exp = 0, touched(r, ob), 1) : 0); return;
}

static void rc_rename(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(3);
    DNode* x = key_get(r, o->db, A(1));
    if (!x) { o_err(o, "ERR no such key"); return; }
    DNode* y = key_get(r, o->db, A(2));
    if (y && NAME("RENAMENX")) { o_int(o, 0); return; }
    if (x == y) { if (NAME("RENAME")) o_ok(o); else o_int(o, 0); return; }
    if (y) key_drop(r, o->db, y);
    x = key_get(r, o->db, A(1));
    bool f;
    Obj* ob = d_del(&r->db[o->db], A(1), &f);
    r->bytes -= (long long)cmd->l[1];
    if (!d_add(&r->db[o->db], A(2), ob)) { obj_free(ob); o_err(o, E_OOM); return; }
    r->bytes += (long long)cmd->l[2];
    touched(r, ob);
    if (NAME("RENAME")) o_ok(o); else o_int(o, 1);
    return;
}

static void rc_keys(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    Dict* d = &r->db[o->db];
    long long now = rs_now(), n = 0;
    for (size_t i = 0; i < d->nb; i++) for (DNode* x = d->b[i]; x; x = x->next) if ((!((Obj*)x->v)->exp || ((Obj*)x->v)->exp > now) && glob(A(1), x->k, x->kl, false)) n++;
    o_arr(o, n);
    for (size_t i = 0; i < d->nb; i++) for (DNode* x = d->b[i]; x; x = x->next) if ((!((Obj*)x->v)->exp || ((Obj*)x->v)->exp > now) && glob(A(1), x->k, x->kl, false)) o_bulk(o, x->k, x->kl);
    return;
}

static void rc_scan(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    bool keyscan = NAME("SCAN");
    ARGC(keyscan ? 2 : 3);
    int at = keyscan ? 1 : 2;
    long long cur;
    if (!num_ll(A(at), &cur) || cur < 0) { o_err(o, "ERR invalid cursor"); return; }
    const char* pat = "*"; size_t pl = 1;
    long long count = 10;
    for (int i = at + 1; i + 1 < argc; i += 2) {
        if (IS(i, "MATCH")) { pat = cmd->a[i + 1]; pl = cmd->l[i + 1]; }
        else if (IS(i, "COUNT") && (!num_ll(A(i + 1), &count) || count < 1)) { o_err(o, E_SYNTAX); return; }
    }
    Dict* d;
    Obj* ob = NULL;
    if (keyscan) d = &r->db[o->db];
    else {
        DNode* x = key_get(r, o->db, A(1));
        if (!x) { o_arr(o, 2); o_str(o, "0"); o_arr(o, 0); return; }
        ob = x->v;
        int want = NAME("HSCAN") ? T_HASH : NAME("SSCAN") ? T_SET : T_ZSET;
        if (ob->type != want) { o_err(o, E_TYPE); return; }
        d = &ob->d;
    }
    // cursore = secchio da cui ripartire (con il dizionario che non cambia, ogni elemento esce una volta)
    size_t b = (size_t)cur;
    long long now = rs_now();
    // un secchio si legge sempre tutto (P3.11: con 1 024 risultati il resto del secchio si saltava e il cursore andava
    // avanti: SCAN non restituiva quelle chiavi); COUNT resta un suggerimento, al massimo ~1 000 per chiamata
    DNode** hits = NULL;
    size_t hcap = 0;
    int nh = 0;
    while (b < d->nb && nh < count && nh < 1000) {
        for (DNode* x = d->b[b]; x; x = x->next)
            if ((!keyscan || !((Obj*)x->v)->exp || ((Obj*)x->v)->exp > now) && glob(pat, pl, x->k, x->kl, false)) {
                if ((size_t)nh == hcap) {
                    DNode** nhp = realloc(hits, sizeof(DNode*) * (hcap = hcap ? hcap * 2 : 64));
                    if (!nhp) { free(hits); o_err(o, E_OOM); return; }
                    hits = nhp;
                }
                hits[nh++] = x;
            }
        b++;
    }
    char nc[24];
    snprintf(nc, sizeof(nc), "%llu", (unsigned long long)(b >= d->nb ? (size_t)0 : b));
    o_arr(o, 2);
    o_str(o, nc);
    o_arr(o, keyscan || ob->type == T_SET ? nh : nh * 2);
    for (int i = 0; i < nh; i++) {
        o_bulk(o, hits[i]->k, hits[i]->kl);
        if (!keyscan && ob->type == T_HASH) o_bulk(o, ((Bstr*)hits[i]->v)->p, ((Bstr*)hits[i]->v)->n);
        if (!keyscan && ob->type == T_ZSET) o_dbl(o, *(double*)hits[i]->v);
    }
    free(hits);
    return;
}

// ── stringhe ──
static void rc_get(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    DNode* x = key_get(r, o->db, A(1));
    if (!x) { r->misses++; if (NAME("STRLEN")) o_int(o, 0); else o_nil(o); return; }
    Obj* ob = x->v;
    if (ob->type != T_STR) { o_err(o, E_TYPE); return; }
    r->hits++;
    if (NAME("STRLEN")) { o_int(o, (long long)ob->s.n); return; }
    o_bulk(o, ob->s.p, ob->s.n);
    if (NAME("GETDEL")) { key_drop(r, o->db, x); r->ver++; }
    return;
}

static void rc_set(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    bool ex = NAME("SETEX") || NAME("PSETEX");
    ARGC(ex ? 4 : 3);
    int vi = ex ? 3 : 2;
    bool nx = NAME("SETNX"), xx = false, keepttl = false, get = NAME("GETSET");
    long long exp = 0;
    if (ex) {
        long long v;
        if (!num_ll(A(2), &v) || v <= 0) { o_err(o, "ERR invalid expire time in 'setex' command"); return; }
        if (!exp_at(v, NAME("SETEX"), true, &exp)) { o_err(o, "ERR invalid expire time in 'setex' command"); return; }
    }
    for (int i = 3; NAME("SET") && i < argc; i++) {
        long long v;
        if (IS(i, "NX")) nx = true;
        else if (IS(i, "XX")) xx = true;
        else if (IS(i, "KEEPTTL")) keepttl = true;
        else if (IS(i, "GET")) get = true;
        else if ((IS(i, "EX") || IS(i, "PX") || IS(i, "EXAT") || IS(i, "PXAT")) && i + 1 < argc) {
            if (!num_ll(A(i + 1), &v) || v <= 0 || !exp_at(v, IS(i, "EX") || IS(i, "EXAT"), IS(i, "EX") || IS(i, "PX"), &exp)) {
                o_err(o, "ERR invalid expire time in 'set' command");
                return;
            }
            i++;
        } else { o_err(o, E_SYNTAX); return; }
    }
    if (nx && xx) { o_err(o, E_SYNTAX); return; }
    DNode* x = key_get(r, o->db, A(1));
    Obj* ob = x ? x->v : NULL;
    if (get && ob && ob->type != T_STR) { o_err(o, E_TYPE); return; }
    if ((nx && ob) || (xx && !ob)) {
        if (get) { if (ob) o_bulk(o, ob->s.p, ob->s.n); else o_nil(o); }
        else if (NAME("SETNX")) o_int(o, 0);
        else o_nil(o);
        return;
    }
    if (!mem_ok(r)) { o_err(o, E_OOM); return; }
    char* nv = malloc(cmd->l[vi] + 1);
    if (!nv) { o_err(o, E_OOM); return; }
    memcpy(nv, cmd->a[vi], cmd->l[vi]);
    nv[cmd->l[vi]] = '\0';
    if (get) { if (ob) o_bulk(o, ob->s.p, ob->s.n); else o_nil(o); }
    if (ob && ob->type != T_STR) { key_drop(r, o->db, x); ob = NULL; }
    long long oldexp = ob ? ob->exp : 0;
    if (!ob && !(ob = key_new(r, o->db, A(1), T_STR))) { free(nv); if (!get) o_err(o, E_OOM); return; }
    r->bytes -= (long long)ob->s.n;
    free(ob->s.p);
    ob->s.p = nv;
    ob->s.n = cmd->l[vi];
    r->bytes += (long long)ob->s.n;
    ob->exp = exp ? exp : keepttl ? oldexp : 0;
    touched(r, ob);
    if (!get) { if (NAME("SETNX")) o_int(o, 1); else o_ok(o); }
    return;
}

static void rc_mget(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(2);
    o_arr(o, argc - 1);
    for (int i = 1; i < argc; i++) {
        DNode* x = key_get(r, o->db, A(i));
        Obj* ob = x ? x->v : NULL;
        if (ob && ob->type == T_STR) { r->hits++; o_bulk(o, ob->s.p, ob->s.n); } else { r->misses++; o_nil(o); }
    }
    return;
}

static void rc_mset(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    if (argc < 3 || argc % 2 == 0) { ARGC(1000000); }
    if (NAME("MSETNX")) for (int i = 1; i < argc; i += 2) if (key_get(r, o->db, A(i))) { o_int(o, 0); return; }
    if (!mem_ok(r)) { o_err(o, E_OOM); return; }
    for (int i = 1; i + 1 < argc; i += 2) {
        DNode* x = key_get(r, o->db, A(i));
        if (x) key_drop(r, o->db, x);
        Obj* ob = key_new(r, o->db, A(i), T_STR);
        if (!ob || !(ob->s.p = malloc(cmd->l[i + 1] + 1))) { o_err(o, E_OOM); return; }
        memcpy(ob->s.p, cmd->a[i + 1], cmd->l[i + 1]);
        ob->s.p[cmd->l[i + 1]] = '\0';
        ob->s.n = cmd->l[i + 1];
        r->bytes += (long long)ob->s.n;
    }
    if (NAME("MSETNX")) o_int(o, 1); else o_ok(o);
    return;
}

static void rc_incr(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    bool by = NAME("INCRBY") || NAME("DECRBY") || NAME("INCRBYFLOAT");
    ARGC(by ? 3 : 2);
    DNode* x = key_get(r, o->db, A(1));
    Obj* ob = x ? x->v : NULL;
    if (ob && ob->type != T_STR) { o_err(o, E_TYPE); return; }
    char buf[64];
    if (NAME("INCRBYFLOAT")) {
        double cur = 0, d;
        if ((ob && !num_dbl(ob->s.p, ob->s.n, &cur)) ) { o_err(o, "ERR value is not a valid float"); return; }
        if (!num_dbl(A(2), &d)) { o_err(o, "ERR value is not a valid float"); return; }
        cur += d;
        if (isinf(cur)) { o_err(o, "ERR increment would produce NaN or Infinity"); return; }
        snprintf(buf, sizeof(buf), "%.17g", cur);
    } else {
        long long cur = 0, d = NAME("INCR") ? 1 : NAME("DECR") ? -1 : 0;
        if (ob && !num_ll(ob->s.p, ob->s.n, &cur)) { o_err(o, E_INT); return; }
        if (by) { if (!num_ll(A(2), &d)) { o_err(o, E_INT); return; } if (NAME("DECRBY")) d = -d; }
        if ((d > 0 && cur > LLONG_MAX - d) || (d < 0 && cur < LLONG_MIN - d)) { o_err(o, "ERR increment or decrement would overflow"); return; }
        cur += d;
        snprintf(buf, sizeof(buf), "%lld", cur);
    }
    if (!ob && !(ob = key_new(r, o->db, A(1), T_STR))) { o_err(o, E_OOM); return; }
    char* nv = strdup(buf);
    if (!nv) { o_err(o, E_OOM); return; }
    r->bytes += (long long)strlen(buf) - (long long)ob->s.n;
    free(ob->s.p);
    ob->s.p = nv;
    ob->s.n = strlen(buf);
    touched(r, ob);
    if (NAME("INCRBYFLOAT")) o_str(o, buf); else o_fmt(o, ":%s\r\n", buf);
    return;
}

static void rc_append(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    ARGC(3);
    DNode* x = key_get(r, o->db, A(1));
    Obj* ob = x ? x->v : NULL;
    if (ob && ob->type != T_STR) { o_err(o, E_TYPE); return; }
    if (!mem_ok(r)) { o_err(o, E_OOM); return; }
    if (!ob && !(ob = key_new(r, o->db, A(1), T_STR))) { o_err(o, E_OOM); return; }
    char* nv = realloc(ob->s.p, ob->s.n + cmd->l[2] + 1);
    if (!nv) { o_err(o, E_OOM); return; }
    memcpy(nv + ob->s.n, cmd->a[2], cmd->l[2]);
    ob->s.p = nv;
    ob->s.n += cmd->l[2];
    ob->s.p[ob->s.n] = '\0';
    r->bytes += (long long)cmd->l[2];
    touched(r, ob);
    o_int(o, (long long)ob->s.n);
    return;
}

// comandi -> funzione, in ordine alfabetico (ricerca binaria senza distinguere maiuscole: run)
typedef struct { const char* name; void (*fn)(Conn* conn, const Cmd* cmd); } RespCmdDef;
static const RespCmdDef RESP_CMDS[] = {
    { "APPEND", rc_append },
    { "AUTH", rc_auth },
    { "CLIENT", rc_client },
    { "COMMAND", rc_command },
    { "CONFIG", rc_config },
    { "DBSIZE", rc_dbsize },
    { "DECR", rc_incr },
    { "DECRBY", rc_incr },
    { "DEL", rc_del },
    { "ECHO", rc_echo },
    { "EVAL", rc_eval },
    { "EVALSHA", rc_eval },
    { "EXISTS", rc_exists },
    { "EXPIRE", rc_expire },
    { "EXPIREAT", rc_expire },
    { "FCALL", rc_eval },
    { "FLUSHALL", rc_flushdb },
    { "FLUSHDB", rc_flushdb },
    { "FUNCTION", rc_eval },
    { "GET", rc_get },
    { "GETDEL", rc_get },
    { "GETSET", rc_set },
    { "HELLO", rc_hello },
    { "HSCAN", rc_scan },
    { "INCR", rc_incr },
    { "INCRBY", rc_incr },
    { "INCRBYFLOAT", rc_incr },
    { "INFO", rc_info },
    { "KEYS", rc_keys },
    { "MGET", rc_mget },
    { "MSET", rc_mset },
    { "MSETNX", rc_mset },
    { "PERSIST", rc_persist },
    { "PEXPIRE", rc_expire },
    { "PEXPIREAT", rc_expire },
    { "PING", rc_ping },
    { "PSETEX", rc_set },
    { "PSUBSCRIBE", rc_subscribe },
    { "PTTL", rc_ttl },
    { "PUBLISH", rc_publish },
    { "PUNSUBSCRIBE", rc_unsubscribe },
    { "QUIT", rc_quit },
    { "RENAME", rc_rename },
    { "RENAMENX", rc_rename },
    { "SCAN", rc_scan },
    { "SCRIPT", rc_eval },
    { "SET", rc_set },
    { "SETEX", rc_set },
    { "SETNX", rc_set },
    { "SSCAN", rc_scan },
    { "STRLEN", rc_get },
    { "SUBSCRIBE", rc_subscribe },
    { "TIME", rc_time },
    { "TTL", rc_ttl },
    { "TYPE", rc_type },
    { "UNLINK", rc_del },
    { "UNSUBSCRIBE", rc_unsubscribe },
    { "ZSCAN", rc_scan },
};

// ── hash ──
// comandi di tipo HASH: x / ob = la chiave e il suo oggetto (NULL se non c'è), già del tipo giusto
static void rt_hash(Conn* conn, const Cmd* cmd, DNode* x, Obj* ob) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    if (NAME("HSET") || NAME("HMSET") || NAME("HSETNX")) {
        if (argc < 4 || argc % 2) { o_fmt(o, "-ERR wrong number of arguments for '%.*s' command\r\n", (int)nl, name); return; }
        if (!ob && !(ob = key_new(r, o->db, A(1), T_HASH))) { o_err(o, E_OOM); return; }
        long long added = 0;
        for (int i = 2; i + 1 < argc; i += 2) {
            DNode* f = d_find(&ob->d, A(i));
            if (f && NAME("HSETNX")) { o_int(o, 0); return; }
            Bstr* v = bs_new(A(i + 1));
            if (!v) { o_err(o, E_OOM); return; }
            if (f) { r->bytes += (long long)v->n - (long long)((Bstr*)f->v)->n; bs_free(f->v); free(f->v); f->v = v; }
            else if (d_add(&ob->d, A(i), v)) { added++; r->bytes += 64 + (long long)cmd->l[i] + (long long)v->n; }
            else { bs_free(v); free(v); o_err(o, E_OOM); return; }
        }
        touched(r, ob);
        if (NAME("HMSET")) o_ok(o); else o_int(o, NAME("HSETNX") ? 1 : added);
        return;
    }
    if (NAME("HGET")) { ARGC(3); DNode* f = ob ? d_find(&ob->d, A(2)) : NULL; if (f) o_bulk(o, ((Bstr*)f->v)->p, ((Bstr*)f->v)->n); else o_nil(o); return; }
    if (NAME("HMGET")) {
        ARGC(3);
        o_arr(o, argc - 2);
        for (int i = 2; i < argc; i++) { DNode* f = ob ? d_find(&ob->d, A(i)) : NULL; if (f) o_bulk(o, ((Bstr*)f->v)->p, ((Bstr*)f->v)->n); else o_nil(o); }
        return;
    }
    if (NAME("HGETALL") || NAME("HKEYS") || NAME("HVALS")) {
        bool all = NAME("HGETALL");
        o_arr(o, ob ? (long long)ob->d.n * (all ? 2 : 1) : 0);
        for (size_t i = 0; ob && i < ob->d.nb; i++)
            for (DNode* f = ob->d.b[i]; f; f = f->next) {
                if (!NAME("HVALS")) o_bulk(o, f->k, f->kl);
                if (!NAME("HKEYS")) o_bulk(o, ((Bstr*)f->v)->p, ((Bstr*)f->v)->n);
            }
        return;
    }
    if (NAME("HDEL")) {
        ARGC(3);
        long long n = 0;
        for (int i = 2; ob && i < argc; i++) {
            bool f;
            Bstr* v = d_del(&ob->d, A(i), &f);
            if (f) { n++; r->bytes -= 64 + (long long)cmd->l[i] + (v ? (long long)v->n : 0); bs_free(v); free(v); }
        }
        if (n) { touched(r, ob); if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); } }
        o_int(o, n);
        return;
    }
    if (NAME("HEXISTS")) { ARGC(3); o_int(o, ob && d_find(&ob->d, A(2)) ? 1 : 0); return; }
    if (NAME("HLEN")) { o_int(o, ob ? (long long)ob->d.n : 0); return; }
    if (NAME("HSTRLEN")) { ARGC(3); DNode* f = ob ? d_find(&ob->d, A(2)) : NULL; o_int(o, f ? (long long)((Bstr*)f->v)->n : 0); return; }
    if (NAME("HINCRBY") || NAME("HINCRBYFLOAT")) {
        ARGC(4);
        if (!ob && !(ob = key_new(r, o->db, A(1), T_HASH))) { o_err(o, E_OOM); return; }
        DNode* f = d_find(&ob->d, A(2));
        char buf[64];
        if (NAME("HINCRBY")) {
            long long cur = 0, d;
            if ((f && !num_ll(((Bstr*)f->v)->p, ((Bstr*)f->v)->n, &cur)) || !num_ll(A(3), &d)) { o_err(o, E_INT); return; }
            if ((d > 0 && cur > LLONG_MAX - d) || (d < 0 && cur < LLONG_MIN - d)) { o_err(o, "ERR increment or decrement would overflow"); return; }
            snprintf(buf, sizeof(buf), "%lld", cur + d);
        } else {
            double cur = 0, d;
            if ((f && !num_dbl(((Bstr*)f->v)->p, ((Bstr*)f->v)->n, &cur)) || !num_dbl(A(3), &d)) { o_err(o, "ERR value is not a valid float"); return; }
            snprintf(buf, sizeof(buf), "%.17g", cur + d);
        }
        Bstr* v = bs_new(buf, strlen(buf));
        if (!v) { o_err(o, E_OOM); return; }
        if (f) { bs_free(f->v); free(f->v); f->v = v; }
        else if (!d_add(&ob->d, A(2), v)) { bs_free(v); free(v); o_err(o, E_OOM); return; }
        else r->bytes += 64 + (long long)cmd->l[2] + (long long)v->n;
        touched(r, ob);
        if (NAME("HINCRBY")) o_fmt(o, ":%s\r\n", buf); else o_str(o, buf);
        return;
    }
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
}

// ── insiemi ──
// comandi di tipo SET: x / ob = la chiave e il suo oggetto (NULL se non c'è), già del tipo giusto
static void rt_set(Conn* conn, const Cmd* cmd, DNode* x, Obj* ob) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    if (NAME("SADD")) {
        ARGC(3);
        if (!ob && !(ob = key_new(r, o->db, A(1), T_SET))) { o_err(o, E_OOM); return; }
        long long n = 0;
        for (int i = 2; i < argc; i++)
            if (!d_find(&ob->d, A(i))) { if (!d_add(&ob->d, A(i), NULL)) { o_err(o, E_OOM); return; } n++; r->bytes += 48 + (long long)cmd->l[i]; }
        touched(r, ob);
        o_int(o, n);
        return;
    }
    if (NAME("SREM")) {
        ARGC(3);
        long long n = 0;
        for (int i = 2; ob && i < argc; i++) { bool f; d_del(&ob->d, A(i), &f); if (f) { n++; r->bytes -= 48 + (long long)cmd->l[i]; } }
        if (n) { touched(r, ob); if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); } }
        o_int(o, n);
        return;
    }
    if (NAME("SMEMBERS")) { o_arr(o, ob ? (long long)ob->d.n : 0); for (size_t i = 0; ob && i < ob->d.nb; i++) for (DNode* m = ob->d.b[i]; m; m = m->next) o_bulk(o, m->k, m->kl); return; }
    if (NAME("SISMEMBER")) { ARGC(3); o_int(o, ob && d_find(&ob->d, A(2)) ? 1 : 0); return; }
    if (NAME("SMISMEMBER")) { ARGC(3); o_arr(o, argc - 2); for (int i = 2; i < argc; i++) o_int(o, ob && d_find(&ob->d, A(i)) ? 1 : 0); return; }
    if (NAME("SCARD")) { o_int(o, ob ? (long long)ob->d.n : 0); return; }
    if (NAME("SPOP")) {
        if (!ob || !ob->d.n) { o_nil(o); return; }
        for (size_t i = 0; i < ob->d.nb; i++)
            if (ob->d.b[i]) {
                DNode* m = ob->d.b[i];
                o_bulk(o, m->k, m->kl);
                r->bytes -= 48 + (long long)m->kl;
                bool f;
                char* kc = malloc(m->kl + 1);
                size_t kl = m->kl;
                if (kc) { memcpy(kc, m->k, kl); d_del(&ob->d, kc, kl, &f); free(kc); }
                break;
            }
        touched(r, ob);
        if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        return;
    }
    if (NAME("SINTER") || NAME("SUNION") || NAME("SDIFF")) {
        // il risultato si costruisce in un dizionario temporaneo
        Dict res = {0};
        for (int k = 1; k < argc; k++) {
            DNode* kx = key_get(r, o->db, A(k));
            Obj* s2 = kx ? kx->v : NULL;
            if (s2 && s2->type != T_SET) { o_err(o, E_TYPE); goto set_done; }
            if (k == 1 || NAME("SUNION")) {
                for (size_t i = 0; s2 && i < s2->d.nb; i++) for (DNode* m = s2->d.b[i]; m; m = m->next) if (!d_find(&res, m->k, m->kl)) d_add(&res, m->k, m->kl, NULL);
                if (NAME("SINTER") && !s2) { for (size_t i = 0; i < res.nb; i++) for (DNode* m = res.b[i]; m; ) { DNode* nx = m->next; free(m); m = nx; } free(res.b); memset(&res, 0, sizeof(res)); }
            } else {
                for (size_t i = 0; i < res.nb; i++)
                    for (DNode** pp = &res.b[i]; *pp; ) {
                        bool in = s2 && d_find(&s2->d, (*pp)->k, (*pp)->kl);
                        if ((NAME("SINTER") && !in) || (NAME("SDIFF") && in)) { DNode* dn = *pp; *pp = dn->next; free(dn); res.n--; }
                        else pp = &(*pp)->next;
                    }
            }
        }
        o_arr(o, (long long)res.n);
        for (size_t i = 0; i < res.nb; i++) for (DNode* m = res.b[i]; m; m = m->next) o_bulk(o, m->k, m->kl);
    set_done:
        for (size_t i = 0; i < res.nb; i++) for (DNode* m = res.b[i]; m; ) { DNode* nx = m->next; free(m); m = nx; }
        free(res.b);
        return;
    }
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
}

// ── insiemi ordinati ──
// comandi di tipo ZSET: x / ob = la chiave e il suo oggetto (NULL se non c'è), già del tipo giusto
static void rt_zset(Conn* conn, const Cmd* cmd, DNode* x, Obj* ob) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    if (NAME("ZADD") || NAME("ZINCRBY")) {
        bool incr = NAME("ZINCRBY"), nx = false, xx = false, ch = false, gt = false, lt = false;
        int i = 2;
        while (!incr && i < argc) {
            if (IS(i, "NX")) nx = true; else if (IS(i, "XX")) xx = true; else if (IS(i, "CH")) ch = true;
            else if (IS(i, "GT")) gt = true; else if (IS(i, "LT")) lt = true; else if (IS(i, "INCR")) incr = true; else break;
            i++;
        }
        if (i >= argc || (argc - i) % 2) { o_err(o, E_SYNTAX); return; }
        if (!ob && !(ob = key_new(r, o->db, A(1), T_ZSET))) { o_err(o, E_OOM); return; }
        long long n = 0;
        double last = 0;
        bool have_last = false;
        for (; i + 1 < argc; i += 2) {
            double sc;
            if (!num_dbl(A(i), &sc)) { o_err(o, "ERR value is not a valid float"); return; }
            DNode* m = d_find(&ob->d, A(i + 1));
            if ((nx && m) || (xx && !m)) continue;
            double nv = m && incr ? *(double*)m->v + sc : sc;
            if (m && ((gt && nv <= *(double*)m->v) || (lt && nv >= *(double*)m->v))) continue;
            if (m) { if (*(double*)m->v != nv) { if (ch) n++; *(double*)m->v = nv; } }
            else {
                double* pv = malloc(sizeof(double));
                if (!pv) { o_err(o, E_OOM); return; }
                *pv = nv;
                if (!d_add(&ob->d, A(i + 1), pv)) { free(pv); o_err(o, E_OOM); return; }
                r->bytes += 56 + (long long)cmd->l[i + 1];
                n++;
            }
            last = nv;
            have_last = true;
        }
        if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        else touched(r, ob);
        if (incr) { if (have_last) o_dbl(o, last); else o_nil(o); } else o_int(o, n);
        return;
    }
    if (NAME("ZSCORE")) { ARGC(3); DNode* m = ob ? d_find(&ob->d, A(2)) : NULL; if (m) o_dbl(o, *(double*)m->v); else o_nil(o); return; }
    if (NAME("ZCARD")) { o_int(o, ob ? (long long)ob->d.n : 0); return; }
    if (NAME("ZREM")) {
        ARGC(3);
        long long n = 0;
        for (int i = 2; ob && i < argc; i++) { bool f; double* v = d_del(&ob->d, A(i), &f); if (f) { n++; free(v); r->bytes -= 56 + (long long)cmd->l[i]; } }
        if (n) { touched(r, ob); if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); } }
        o_int(o, n);
        return;
    }
    if (NAME("ZRANGE") || NAME("ZREVRANGE") || NAME("ZRANGEBYSCORE") || NAME("ZREVRANGEBYSCORE") || NAME("ZCOUNT") ||
        NAME("ZREMRANGEBYSCORE") || NAME("ZREMRANGEBYRANK") || NAME("ZRANK") || NAME("ZREVRANK") || NAME("ZPOPMIN") || NAME("ZPOPMAX")) {
        // il numero di argomenti prima della copia ordinata: ARGC esce con return
        bool rank = NAME("ZRANK") || NAME("ZREVRANK"), pop = NAME("ZPOPMIN") || NAME("ZPOPMAX");
        ARGC(rank ? 3 : pop ? 2 : 4);
        size_t n = 0;
        ZItem* v = ob ? z_sorted(ob, &n) : NULL;
        bool rev = NAME("ZREVRANGE") || NAME("ZREVRANGEBYSCORE") || NAME("ZREVRANK") || NAME("ZPOPMAX");
        bool byscore = NAME("ZRANGEBYSCORE") || NAME("ZREVRANGEBYSCORE") || NAME("ZCOUNT") || NAME("ZREMRANGEBYSCORE");
        bool withscores = false;
        long long off = 0, lim = -1;
        for (int i = 4; i < argc; i++) {
            if (IS(i, "WITHSCORES")) withscores = true;
            else if (IS(i, "BYSCORE")) byscore = true;
            else if (IS(i, "REV")) rev = !rev;
            else if (IS(i, "LIMIT") && i + 2 < argc) { if (!num_ll(A(i + 1), &off) || !num_ll(A(i + 2), &lim)) { free(v); o_err(o, E_INT); return; } i += 2; }
        }
        if (rank) {
            long long rk = -1;
            for (size_t i = 0; i < n; i++) if (v[i].ml == cmd->l[2] && !memcmp(v[i].m, cmd->a[2], v[i].ml)) rk = (long long)i;
            if (rk < 0) o_nil(o); else o_int(o, rev ? (long long)n - 1 - rk : rk);
            free(v);
            return;
        }
        if (pop) {
            long long cnt = 1;
            if (argc > 2 && (!num_ll(A(2), &cnt) || cnt < 0)) { free(v); o_err(o, E_INT); return; }
            if ((size_t)cnt > n) cnt = (long long)n;
            o_arr(o, cnt * 2);
            for (long long i = 0; i < cnt; i++) {
                ZItem* it = &v[rev ? n - 1 - (size_t)i : (size_t)i];
                o_bulk(o, it->m, it->ml);
                o_dbl(o, it->sc);
            }
            for (long long i = 0; i < cnt; i++) {
                ZItem* it = &v[rev ? n - 1 - (size_t)i : (size_t)i];
                char* mc = malloc(it->ml + 1);
                size_t ml = it->ml;
                if (mc) { memcpy(mc, it->m, ml); bool f; double* pv = d_del(&ob->d, mc, ml, &f); free(pv); free(mc); r->bytes -= 56 + (long long)ml; }
            }
            free(v);
            if (ob && cnt) { touched(r, ob); if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); } }
            return;
        }
        // indici [from, to] nell'ordine scelto
        long long from = 0, to = -1;
        if (byscore) {
            double lo, hi;
            bool elo, ehi;
            const char* a1 = cmd->a[2]; size_t l1 = cmd->l[2];
            const char* a2 = cmd->a[3]; size_t l2 = cmd->l[3];
            if (rev && !NAME("ZCOUNT") && !NAME("ZREMRANGEBYSCORE")) { const char* t = a1; a1 = a2; a2 = t; size_t tl = l1; l1 = l2; l2 = tl; }
            if (!z_bound(a1, l1, &lo, &elo) || !z_bound(a2, l2, &hi, &ehi)) { free(v); o_err(o, "ERR min or max is not a float"); return; }
            long long a = -1, b = -1;
            for (size_t i = 0; i < n; i++) {
                bool in = (elo ? v[i].sc > lo : v[i].sc >= lo) && (ehi ? v[i].sc < hi : v[i].sc <= hi);
                if (in) { if (a < 0) a = (long long)i; b = (long long)i; }
            }
            if (a < 0) { from = 1; to = 0; } else { from = a; to = b; }
            if (rev) { long long t = (long long)n - 1 - to; to = (long long)n - 1 - from; from = t; }
        } else {
            if (!num_ll(A(2), &from) || !num_ll(A(3), &to)) { free(v); o_err(o, E_INT); return; }
            if (from < 0) from += (long long)n;
            if (to < 0) to += (long long)n;
            if (from < 0) from = 0;
            if (to >= (long long)n) to = (long long)n - 1;
        }
        if (byscore && !NAME("ZCOUNT") && (off || lim >= 0)) {
            // LIMIT come Redis: offset negativo o oltre la fine = vuoto; niente somme che traboccano
            if (off < 0 || off > to - from + 1) { from = 1; to = 0; }
            else { from += off; if (lim >= 0 && lim < to - from + 1) to = from + lim - 1; }
        }
        long long cnt = to >= from ? to - from + 1 : 0;
        if (NAME("ZCOUNT")) { o_int(o, cnt); free(v); return; }
        if (NAME("ZREMRANGEBYSCORE") || NAME("ZREMRANGEBYRANK")) {
            for (long long i = from; i <= to; i++) {
                ZItem* it = &v[(size_t)i];
                char* mc = malloc(it->ml + 1);
                size_t ml = it->ml;
                if (mc) { memcpy(mc, it->m, ml); bool f; double* pv = d_del(&ob->d, mc, ml, &f); free(pv); free(mc); r->bytes -= 56 + (long long)ml; }
            }
            free(v);
            if (ob && cnt) { touched(r, ob); if (!ob->d.n) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); } }
            o_int(o, cnt);
            return;
        }
        o_arr(o, withscores ? cnt * 2 : cnt);
        for (long long i = from; i <= to; i++) {
            ZItem* it = &v[rev ? n - 1 - (size_t)i : (size_t)i];
            o_bulk(o, it->m, it->ml);
            if (withscores) o_dbl(o, it->sc);
        }
        free(v);
        return;
    }
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
    return;
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
}

// ── liste ──
// comandi di tipo LIST: x / ob = la chiave e il suo oggetto (NULL se non c'è), già del tipo giusto
static void rt_list(Conn* conn, const Cmd* cmd, DNode* x, Obj* ob) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
    if (NAME("LPUSH") || NAME("RPUSH") || NAME("LPUSHX") || NAME("RPUSHX")) {
        ARGC(3);
        bool left = name[0] == 'L' || name[0] == 'l', onlyx = name[nl - 1] == 'X' || name[nl - 1] == 'x';
        if (!ob && onlyx) { o_int(o, 0); return; }
        if (!ob && !(ob = key_new(r, o->db, A(1), T_LIST))) { o_err(o, E_OOM); return; }
        for (int i = 2; i < argc; i++) { if (!l_push(ob, A(i), left)) { o_err(o, E_OOM); return; } r->bytes += 24 + (long long)cmd->l[i]; }
        touched(r, ob);
        rc_broadcast(&r->cv);                      // (chi aspetta in BLPOP)
        o_int(o, (long long)ob->ln);
        return;
    }
    if (NAME("LPOP") || NAME("RPOP")) {
        bool left = name[0] == 'L' || name[0] == 'l';
        long long cnt = -1;
        if (argc > 2 && (!num_ll(A(2), &cnt) || cnt < 0)) { o_err(o, E_INT); return; }
        if (!ob) { if (cnt >= 0) o_raw(o, "*-1\r\n", 5); else o_nil(o); return; }
        long long k = cnt < 0 ? 1 : cnt;
        if (k > (long long)ob->ln) k = (long long)ob->ln;
        if (cnt >= 0) o_arr(o, k);
        for (long long i = 0; i < k; i++) { Bstr b = l_pop(ob, left); o_bulk(o, b.p, b.n); r->bytes -= 24 + (long long)b.n; free(b.p); }
        touched(r, ob);
        if (!ob->ln) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        return;
    }
    if (NAME("LLEN")) { o_int(o, ob ? (long long)ob->ln : 0); return; }
    if (NAME("LINDEX")) {
        ARGC(3);
        long long i;
        if (!num_ll(A(2), &i)) { o_err(o, E_INT); return; }
        if (!ob) { o_nil(o); return; }
        if (i < 0) i += (long long)ob->ln;
        if (i < 0 || i >= (long long)ob->ln) { o_nil(o); return; }
        Bstr* b = l_at(ob, i);
        o_bulk(o, b->p, b->n);
        return;
    }
    if (NAME("LRANGE") || NAME("LTRIM")) {
        ARGC(4);
        long long a, b;
        if (!num_ll(A(2), &a) || !num_ll(A(3), &b)) { o_err(o, E_INT); return; }
        long long n = ob ? (long long)ob->ln : 0;
        if (a < 0) a += n;
        if (b < 0) b += n;
        if (a < 0) a = 0;
        if (b >= n) b = n - 1;
        if (NAME("LRANGE")) {
            o_arr(o, b >= a ? b - a + 1 : 0);
            for (long long i = a; i <= b; i++) { Bstr* e = l_at(ob, i); o_bulk(o, e->p, e->n); }
            return;
        }
        if (ob) {                                   // LTRIM: tiene [a, b]
            long long keep_from = a, keep_to = b;
            if (keep_from > keep_to) { keep_from = 0; keep_to = -1; }
            for (long long i = 0; i < keep_from; i++) { Bstr e = l_pop(ob, true); r->bytes -= 24 + (long long)e.n; free(e.p); }
            long long after = (long long)ob->ln - (keep_to - keep_from + 1);
            for (long long i = 0; i < after; i++) { Bstr e = l_pop(ob, false); r->bytes -= 24 + (long long)e.n; free(e.p); }
            touched(r, ob);
            if (!ob->ln) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        }
        o_ok(o);
        return;
    }
    if (NAME("LSET")) {
        ARGC(4);
        long long i;
        if (!num_ll(A(2), &i)) { o_err(o, E_INT); return; }
        if (!ob) { o_err(o, "ERR no such key"); return; }
        if (i < 0) i += (long long)ob->ln;
        if (i < 0 || i >= (long long)ob->ln) { o_err(o, "ERR index out of range"); return; }
        Bstr* e = l_at(ob, i);
        char* nv = malloc(cmd->l[3] + 1);
        if (!nv) { o_err(o, E_OOM); return; }
        memcpy(nv, cmd->a[3], cmd->l[3]);
        nv[cmd->l[3]] = '\0';
        r->bytes += (long long)cmd->l[3] - (long long)e->n;
        free(e->p);
        e->p = nv;
        e->n = cmd->l[3];
        touched(r, ob);
        o_ok(o);
        return;
    }
    if (NAME("LREM")) {
        ARGC(4);
        long long cnt;
        if (!num_ll(A(2), &cnt)) { o_err(o, E_INT); return; }
        if (!ob) { o_int(o, 0); return; }
        // si ricostruisce la lista senza gli elementi tolti
        long long removed = 0, n = (long long)ob->ln;
        Bstr* keep = malloc(sizeof(Bstr) * (size_t)(n ? n : 1));
        if (!keep) { o_err(o, E_OOM); return; }
        bool* drop = calloc((size_t)(n ? n : 1), 1);
        if (!drop) { free(keep); o_err(o, E_OOM); return; }
        long long lim = cnt < 0 ? -cnt : cnt;
        for (long long k = 0; k < n; k++) {
            long long i = cnt < 0 ? n - 1 - k : k;
            Bstr* e = l_at(ob, i);
            if (e->n == cmd->l[3] && !memcmp(e->p, cmd->a[3], e->n) && (!lim || removed < lim)) { drop[i] = true; removed++; }
        }
        long long kn = 0;
        for (long long i = 0; i < n; i++) { Bstr* e = l_at(ob, i); if (drop[i]) { r->bytes -= 24 + (long long)e->n; free(e->p); } else keep[kn++] = *e; }
        free(ob->l);
        ob->l = keep;
        ob->lc = (size_t)(n ? n : 1);
        ob->lh = 0;
        ob->ln = (size_t)kn;
        free(drop);
        if (removed) touched(r, ob);
        if (!ob->ln) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        o_int(o, removed);
        return;
    }
    if (NAME("RPOPLPUSH") || NAME("LMOVE")) {
        ARGC(NAME("LMOVE") ? 5 : 3);
        bool from_left = NAME("LMOVE") && IS(3, "LEFT"), to_left = !NAME("LMOVE") || IS(4, "LEFT");
        if (!ob || !ob->ln) { o_nil(o); return; }
        DNode* dx = key_get(r, o->db, A(2));
        Obj* dst = dx ? dx->v : NULL;
        if (dst && dst->type != T_LIST) { o_err(o, E_TYPE); return; }
        Bstr e = l_pop(ob, from_left);
        touched(r, ob);
        if (!dst) {
            if (!ob->ln && cmd->l[1] == cmd->l[2] && !memcmp(cmd->a[1], cmd->a[2], cmd->l[1])) dst = ob;   // stessa lista
            else if (!(dst = key_new(r, o->db, A(2), T_LIST))) { free(e.p); o_err(o, E_OOM); return; }
        }
        bool ok = l_push(dst, e.p, e.n, to_left);
        o_bulk(o, e.p, e.n);
        free(e.p);
        if (!ok) return;
        touched(r, dst);
        if (!ob->ln && dst != ob) { DNode* kx = key_get(r, o->db, A(1)); if (kx) key_drop(r, o->db, kx); }
        rc_broadcast(&r->cv);
        return;
    }
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
}

#undef NAME
#undef ARGC

// risposta di un comando (sotto r->mx). Torna false per BLPOP / BRPOP che deve aspettare (gestito dal chiamante)
static void run(Conn* conn, const Cmd* cmd) {
    struct { Conn* c; const Cmd* cur; } X = { conn, cmd }, *c = (void*)&X;
    RespStore* r = conn->r;
    int argc = cmd->n;
    Conn* o = conn;
    const char* name = cmd->a[0];
    size_t nl = cmd->l[0];
#define NAME(w) (nl == sizeof(w) - 1 && !strncasecmp(name, w, sizeof(w) - 1))
#define ARGC(min) if (argc < (min)) { o_fmt(o, "-ERR wrong number of arguments for '%.*s' command\r\n", (int)(nl < 40 ? nl : 40), name); return; }
    r->cmds++;
    sweep(r, o->db);
    {                                                  // comandi con una funzione propria (RESP_CMDS)
        size_t lo = 0, hi = sizeof(RESP_CMDS) / sizeof(RESP_CMDS[0]);
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            const char* k = RESP_CMDS[mid].name;
            size_t kl = strlen(k);
            int d = strncasecmp(name, k, nl < kl ? nl : kl);
            if (!d) d = nl < kl ? -1 : nl > kl ? 1 : 0;
            if (!d) { RESP_CMDS[mid].fn(conn, cmd); return; }
            if (d < 0) hi = mid; else lo = mid + 1;
        }
    }
    // ── connessione e server ──
    if (NAME("SELECT")) {
        ARGC(2);
        long long d;
        if (!num_ll(A(1), &d) || d < 0 || d >= NDB) { o_err(o, "ERR DB index is out of range"); return; }
        o->db = (int)d; o_ok(o); return;
    }
    // ── hash, insiemi, insiemi ordinati, liste: la chiave del tipo giusto ──
    int want = -1;
    if (nl >= 2 && (name[0] == 'H' || name[0] == 'h')) want = T_HASH;
    else if (nl >= 2 && (name[0] == 'S' || name[0] == 's') && !NAME("SET") && !NAME("SETEX") && !NAME("SETNX") && !NAME("STRLEN")) want = T_SET;
    else if (nl >= 2 && (name[0] == 'Z' || name[0] == 'z')) want = T_ZSET;
    else if (NAME("LPUSH") || NAME("RPUSH") || NAME("LPUSHX") || NAME("RPUSHX") || NAME("LPOP") || NAME("RPOP") || NAME("LLEN") ||
             NAME("LRANGE") || NAME("LINDEX") || NAME("LSET") || NAME("LREM") || NAME("LTRIM") || NAME("RPOPLPUSH") || NAME("LMOVE") ||
             NAME("BLPOP") || NAME("BRPOP")) want = T_LIST;
    if (want < 0) { o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name); return; }
    ARGC(2);
    DNode* x = key_get(r, o->db, A(1));
    Obj* ob = x ? x->v : NULL;
    if (ob && ob->type != want) { o_err(o, E_TYPE); return; }
    bool writes = NAME("HSET") || NAME("HMSET") || NAME("HSETNX") || NAME("HINCRBY") || NAME("HINCRBYFLOAT") || NAME("SADD") ||
                  NAME("ZADD") || NAME("ZINCRBY") || NAME("LPUSH") || NAME("RPUSH") || NAME("RPOPLPUSH") || NAME("LMOVE");
    if (writes && !mem_ok(r)) { o_err(o, E_OOM); return; }
    if (want == T_HASH) { rt_hash(conn, cmd, x, ob); return; }
    if (want == T_SET) { rt_set(conn, cmd, x, ob); return; }
    if (want == T_ZSET) { rt_zset(conn, cmd, x, ob); return; }
    if (want == T_LIST) { rt_list(conn, cmd, x, ob); return; }
    o_fmt(o, "-ERR unknown command '%.*s'\r\n", (int)(nl < 40 ? nl : 40), name);
#undef NAME
#undef ARGC
}

// messaggio ai sottoscrittori (sotto r->mx): ognuno riceve sul suo socket, con il suo lock delle scritture
static void pub_send(RespStore* r, const char* ch, size_t chl, const char* msg, size_t ml) {
    for (int i = 0; i < r->nsubs; i++) {
        Sub* sb = &r->subs[i];
        bool hit = sb->pattern ? glob(sb->ch, sb->chl, ch, chl, false) : (sb->chl == chl && !memcmp(sb->ch, ch, chl));
        if (!hit) continue;
        char head[96];
        size_t need = chl + ml + sb->chl + 128;
        char* b = malloc(need);
        if (!b) continue;
        size_t n = 0;
        if (sb->pattern) n += (size_t)snprintf(b + n, need - n, "*4\r\n$8\r\npmessage\r\n$%llu\r\n", (unsigned long long)sb->chl), memcpy(b + n, sb->ch, sb->chl), n += sb->chl, n += (size_t)snprintf(b + n, need - n, "\r\n");
        else n += (size_t)snprintf(b + n, need - n, "*3\r\n$7\r\nmessage\r\n");
        int hl = snprintf(head, sizeof(head), "$%llu\r\n", (unsigned long long)chl);
        memcpy(b + n, head, (size_t)hl); n += (size_t)hl;
        memcpy(b + n, ch, chl); n += chl;
        memcpy(b + n, "\r\n", 2); n += 2;
        hl = snprintf(head, sizeof(head), "$%llu\r\n", (unsigned long long)ml);
        memcpy(b + n, head, (size_t)hl); n += (size_t)hl;
        memcpy(b + n, msg, ml); n += ml;
        memcpy(b + n, "\r\n", 2); n += 2;
        rm_lock(&sb->c->wmx);
        send_all_fd(sb->c->fd, b, n);
        rm_unlock(&sb->c->wmx);
        free(b);
    }
}

// ── MULTI / EXEC / WATCH e attese di BLPOP ──

static void cmd_free(Cmd* c) { for (int i = 0; i < c->n; i++) free(c->a[i]); free(c->a); free(c->l); c->a = NULL; c->l = NULL; c->n = 0; }

static bool name_is(const Cmd* c, const char* w) { size_t n = strlen(w); return c->l[0] == n && !strncasecmp(c->a[0], w, n); }

static void unwatch(Conn* c) { for (int i = 0; i < c->nwatch; i++) free(c->watch[i].k); c->nwatch = 0; c->watch_overflow = false; }

// BLPOP / BRPOP k1 k2 ... timeout: il primo elemento disponibile, aspettando fino a timeout secondi (0 = per sempre)
static void blocking_pop(Conn* c, const Cmd* cmd) {
    RespStore* r = c->r;
    double tmo;
    if (cmd->n < 3 || !num_dbl(cmd->a[cmd->n - 1], cmd->l[cmd->n - 1], &tmo) || tmo < 0) {
        rm_lock(&r->mx);
        o_err(c, cmd->n < 3 ? "ERR wrong number of arguments for 'blpop' command" : "ERR timeout is not a float or out of range");
        rm_unlock(&r->mx);
        return;
    }
    bool left = cmd->a[0][1] == 'L' || cmd->a[0][1] == 'l';
    long long until = tmo > 0 ? rs_now() + (long long)(tmo * 1000) : 0;
    rm_lock(&r->mx);
    for (;;) {
        for (int i = 1; i < cmd->n - 1; i++) {
            DNode* x = key_get(r, c->db, cmd->a[i], cmd->l[i]);
            Obj* ob = x ? x->v : NULL;
            if (ob && ob->type != T_LIST) { o_err(c, E_TYPE); rm_unlock(&r->mx); return; }
            if (!ob || !ob->ln) continue;
            Bstr b = l_pop(ob, left);
            r->bytes -= 24 + (long long)b.n;
            touched(r, ob);
            o_arr(c, 2);
            o_bulk(c, cmd->a[i], cmd->l[i]);
            o_bulk(c, b.p, b.n);
            free(b.p);
            if (!ob->ln) key_drop(r, c->db, x);
            rm_unlock(&r->mx);
            return;
        }
        long long now = rs_now();
        if ((until && now >= until) || (c->stop && atomic_load(c->stop))) { o_raw(c, "*-1\r\n", 5); rm_unlock(&r->mx); return; }
        long long left_ms = until ? until - now : 200;
        rc_wait_ms(&r->cv, &r->mx, (int)(left_ms > 200 ? 200 : left_ms < 1 ? 1 : left_ms));
    }
}

static void handle(Conn* c, Cmd* cmd) {
    RespStore* r = c->r;
    // in modalità sottoscrizione solo questi (come Redis)
    if (c->subscribed && !name_is(cmd, "SUBSCRIBE") && !name_is(cmd, "UNSUBSCRIBE") && !name_is(cmd, "PSUBSCRIBE") &&
        !name_is(cmd, "PUNSUBSCRIBE") && !name_is(cmd, "PING") && !name_is(cmd, "QUIT")) {
        o_err(c, "ERR only (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT allowed in this context");
        return;
    }
    if (name_is(cmd, "MULTI")) {
        if (c->multi) o_err(c, "ERR MULTI calls can not be nested");
        else { c->multi = true; c->multi_err = false; o_ok(c); }
        return;
    }
    if (name_is(cmd, "DISCARD")) {
        if (!c->multi) { o_err(c, "ERR DISCARD without MULTI"); return; }
        for (int i = 0; i < c->nq; i++) cmd_free(&c->queue[i]);
        c->nq = 0; c->multi = false; unwatch(c); o_ok(c);
        return;
    }
    if (name_is(cmd, "WATCH")) {
        if (c->multi) { o_err(c, "ERR WATCH inside MULTI is not allowed"); return; }
        rm_lock(&r->mx);
        for (int i = 1; i < cmd->n; i++) {
            if (c->nwatch >= 32) { c->watch_overflow = true; continue; }
            DNode* x = key_get(r, c->db, cmd->a[i], cmd->l[i]);
            c->watch[c->nwatch].db = c->db;
            c->watch[c->nwatch].k = malloc(cmd->l[i] + 1);
            if (!c->watch[c->nwatch].k) continue;
            memcpy(c->watch[c->nwatch].k, cmd->a[i], cmd->l[i]);
            c->watch[c->nwatch].kl = cmd->l[i];
            c->watch[c->nwatch].ver = x ? ((Obj*)x->v)->ver : 0;
            c->nwatch++;
        }
        rm_unlock(&r->mx);
        o_ok(c);
        return;
    }
    if (name_is(cmd, "UNWATCH")) { unwatch(c); o_ok(c); return; }
    if (name_is(cmd, "EXEC")) {
        if (!c->multi) { o_err(c, "ERR EXEC without MULTI"); return; }
        c->multi = false;
        rm_lock(&r->mx);
        bool changed = c->watch_overflow;
        for (int i = 0; i < c->nwatch && !changed; i++) {
            DNode* x = key_get(r, c->watch[i].db, c->watch[i].k, c->watch[i].kl);
            changed = (x ? ((Obj*)x->v)->ver : 0) != c->watch[i].ver;
        }
        if (c->multi_err) { o_err(c, "EXECABORT Transaction discarded because of previous errors."); }
        else if (changed) o_raw(c, "*-1\r\n", 5);
        else {
            o_arr(c, c->nq);
            for (int i = 0; i < c->nq; i++) {
                if (name_is(&c->queue[i], "BLPOP") || name_is(&c->queue[i], "BRPOP")) {   // in EXEC non si aspetta: come RPOP / LPOP
                    o_raw(c, "*-1\r\n", 5);
                    continue;
                }
                run(c, &c->queue[i]);
            }
        }
        rm_unlock(&r->mx);
        for (int i = 0; i < c->nq; i++) cmd_free(&c->queue[i]);
        c->nq = 0;
        unwatch(c);
        return;
    }
    if (c->multi) {                                      // in coda (la sintassi si controlla a EXEC)
        if (c->nq == c->cq) {
            int nc = c->cq ? c->cq * 2 : 16;
            Cmd* nq = realloc(c->queue, sizeof(Cmd) * (size_t)nc);
            if (!nq) { c->multi_err = true; o_err(c, "ERR out of memory"); return; }
            c->queue = nq;
            c->cq = nc;
        }
        c->queue[c->nq++] = *cmd;
        memset(cmd, 0, sizeof(*cmd));                    // (ora è della coda)
        o_raw(c, "+QUEUED\r\n", 9);
        return;
    }
    if (name_is(cmd, "BLPOP") || name_is(cmd, "BRPOP")) { blocking_pop(c, cmd); return; }
    rm_lock(&r->mx);
    run(c, cmd);
    rm_unlock(&r->mx);
}

// ── lettura delle richieste ──

typedef struct { char* b; size_t n, at, cap; } InB;

// legge altri byte (al più 200 ms per tornare a guardare stop); false a connessione chiusa
static bool more(Conn* c, InB* in) {
    if (in->at > 0 && in->at == in->n) in->at = in->n = 0;
    if (in->n == in->cap) {
        if (in->at > 0) { memmove(in->b, in->b + in->at, in->n - in->at); in->n -= in->at; in->at = 0; }
        else {
            size_t nc = in->cap ? in->cap * 2 : 16384;
            if (nc > (size_t)MAX_BULK * 2 + 65536) return false;
            char* nb = realloc(in->b, nc);
            if (!nb) return false;
            in->b = nb;
            in->cap = nc;
        }
    }
    for (;;) {
        if (c->stop && atomic_load(c->stop)) return false;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(c->fd, &rd);
        struct timeval tv = { 0, 200000 };
        int s = select((int)c->fd + 1, &rd, NULL, NULL, &tv);
        if (s < 0 && errno == EINTR) continue;
        if (s < 0) return false;
        if (s == 0) continue;
        int g = (int)recv(c->fd, in->b + in->n, (int)(in->cap - in->n), 0);
        if (g <= 0) return false;
        in->n += (size_t)g;
        return true;
    }
}

// una riga "\r\n" a partire da in->at (NULL se non è ancora arrivata tutta)
static char* line_at(InB* in, size_t* len) {
    for (size_t i = in->at; i + 1 < in->n; i++)
        if (in->b[i] == '\r' && in->b[i + 1] == '\n') { *len = i - in->at; return in->b + in->at; }
    return NULL;
}

// un comando: array RESP di stringhe ("*2\r\n$3\r\nGET\r\n$1\r\nk\r\n") o riga in linea ("PING\r\n"). 1 = letto,
// 0 = connessione chiusa, -1 = errore di protocollo (risposto)
static int read_cmd(Conn* c, InB* in, Cmd* cmd) {
    memset(cmd, 0, sizeof(*cmd));
    for (;;) {
        size_t ll;
        char* ln = line_at(in, &ll);
        if (!ln) { if (in->n - in->at > 65536 && (in->n == in->at || in->b[in->at] != '*')) { o_err(c, "ERR Protocol error: too big inline request"); return -1; } if (!more(c, in)) return 0; continue; }
        if (ln[0] != '*') {                              // in linea (telnet, redis-cli --pipe)
            char* t = malloc(ll + 1);
            if (!t) return 0;
            memcpy(t, ln, ll);
            t[ll] = '\0';
            in->at += ll + 2;
            int cap = 8;
            cmd->a = malloc(sizeof(char*) * (size_t)cap);
            cmd->l = malloc(sizeof(size_t) * (size_t)cap);
            for (char* p = strtok(t, " \t"); p && cmd->a && cmd->l; p = strtok(NULL, " \t")) {
                if (cmd->n == cap) { cap *= 2; cmd->a = realloc(cmd->a, sizeof(char*) * (size_t)cap); cmd->l = realloc(cmd->l, sizeof(size_t) * (size_t)cap); if (!cmd->a || !cmd->l) break; }
                cmd->a[cmd->n] = strdup(p);
                cmd->l[cmd->n] = strlen(p);
                cmd->n++;
            }
            free(t);
            if (!cmd->n) { cmd_free(cmd); continue; }    // riga vuota
            return 1;
        }
        long long n;
        if (!num_ll(ln + 1, ll - 1, &n) || n > MAX_ARGS) { o_err(c, "ERR Protocol error: invalid multibulk length"); return -1; }
        if (n <= 0) { in->at += ll + 2; continue; }
        // tutto il comando deve essere arrivato: si ricomincia dall'inizio finché non c'è
        size_t at = in->at + ll + 2;
        bool complete = true;
        for (long long i = 0; i < n && complete; i++) {
            size_t bl = 0;
            char* hl = NULL;
            for (size_t k = at; k + 1 < in->n; k++) if (in->b[k] == '\r' && in->b[k + 1] == '\n') { hl = in->b + at; bl = k - at; break; }
            if (!hl) { complete = false; break; }
            long long sz;
            if (hl[0] != '$' || !num_ll(hl + 1, bl - 1, &sz) || sz < 0 || sz > (long long)MAX_BULK) { o_err(c, "ERR Protocol error: invalid bulk length"); return -1; }
            if (at + bl + 2 + (size_t)sz + 2 > in->n) { complete = false; break; }
            at += bl + 2 + (size_t)sz + 2;
        }
        if (!complete) { if (!more(c, in)) return 0; continue; }
        cmd->a = malloc(sizeof(char*) * (size_t)n);
        cmd->l = malloc(sizeof(size_t) * (size_t)n);
        if (!cmd->a || !cmd->l) { free(cmd->a); free(cmd->l); memset(cmd, 0, sizeof(*cmd)); return 0; }
        at = in->at + ll + 2;
        for (long long i = 0; i < n; i++) {
            size_t bl = 0;
            for (size_t k = at; k + 1 < in->n; k++) if (in->b[k] == '\r' && in->b[k + 1] == '\n') { bl = k - at; break; }
            long long sz = 0;
            num_ll(in->b + at + 1, bl - 1, &sz);
            at += bl + 2;
            cmd->a[i] = malloc((size_t)sz + 1);
            if (!cmd->a[i]) { cmd->n = (int)i; cmd_free(cmd); return 0; }
            memcpy(cmd->a[i], in->b + at, (size_t)sz);
            cmd->a[i][sz] = '\0';
            cmd->l[i] = (size_t)sz;
            at += (size_t)sz + 2;
        }
        cmd->n = (int)n;
        in->at = at;
        return 1;
    }
}

void resp_serve(RespStore* r, resp_sock fd, atomic_int* stop) {
    Conn* c = calloc(1, sizeof(Conn));
    if (!c) { rs_close(fd); return; }
    c->r = r;
    c->fd = fd;
    c->stop = stop;
    rm_init(&c->wmx);
    rm_lock(&r->mx);
    r->conns++;
    rm_unlock(&r->mx);
    InB in = {0};
    for (;;) {
        Cmd cmd;
        int k = read_cmd(c, &in, &cmd);
        if (k <= 0) { flush_out(c); break; }
        handle(c, &cmd);
        cmd_free(&cmd);
        // risposte in fila (pipeline): si mandano quando non c'è altro già arrivato da leggere
        if (in.at >= in.n || c->quit) { if (!flush_out(c)) break; }
        if (c->quit) break;
    }
    rm_lock(&r->mx);
    for (int i = 0; i < r->nsubs; ) if (r->subs[i].c == c) { free(r->subs[i].ch); r->subs[i] = r->subs[--r->nsubs]; } else i++;
    r->conns--;
    rm_unlock(&r->mx);
    for (int i = 0; i < c->nq; i++) cmd_free(&c->queue[i]);
    free(c->queue);
    unwatch(c);
    free(in.b);
    free(c->out);
    rm_free(&c->wmx);
    free(c);
    rs_close(fd);
}

// ── archivio ──

RespStore* resp_store_new(long long max_bytes) {
    RespStore* r = calloc(1, sizeof(RespStore));
    if (!r) return NULL;
    rm_init(&r->mx);
    rc_init(&r->cv);
    r->max = max_bytes > 0 ? max_bytes : 256LL << 20;
    r->started = rs_now();
    return r;
}

void resp_store_free(RespStore* r) {
    if (!r) return;
    for (int i = 0; i < NDB; i++) {
        Dict* d = &r->db[i];
        for (size_t b = 0; b < d->nb; b++) for (DNode* x = d->b[b]; x; ) { DNode* nx = x->next; obj_free(x->v); free(x); x = nx; }
        free(d->b);
    }
    for (int i = 0; i < r->nsubs; i++) free(r->subs[i].ch);
    free(r->subs);
    rc_free(&r->cv);
    rm_free(&r->mx);
    free(r);
}

long long resp_keys(RespStore* r) {
    rm_lock(&r->mx);
    long long n = 0;
    for (int i = 0; i < NDB; i++) n += (long long)r->db[i].n;
    rm_unlock(&r->mx);
    return n;
}

long long resp_bytes(RespStore* r) {
    rm_lock(&r->mx);
    long long b = r->bytes;
    rm_unlock(&r->mx);
    return b;
}
