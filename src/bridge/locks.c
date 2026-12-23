#include "../../include/common.h"
/*
SCOPO: gestore dei lock delle tabelle (vedi locks.h).
       Tabella dei lock: (database, tabella) -> proprietari con il loro modo. Un mutex proprio la
       protegge. Le attese sono in coda (FIFO): chi aspetta riceve un numero d'ordine e chi arriva dopo
       non lo scavalca su una tabella in conflitto, così un flusso continuo di letture non affama una
       scrittura. Chi aspetta dorme su una variabile di condizione, svegliato a ogni rilascio (nessun
       polling); il rilevamento dei deadlock segue tutto il grafo delle attese (titolari e chi è in coda
       davanti) con un insieme dei visitati.
*/
#include "locks.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <strings.h>
#include "sv_alloc.h"

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  static SRWLOCK            g_mx = SRWLOCK_INIT;
  static CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
  static void mx_lock(void)   { AcquireSRWLockExclusive(&g_mx); }
  static void mx_unlock(void) { ReleaseSRWLockExclusive(&g_mx); }
  static void cv_wait_ms(int ms) { SleepConditionVariableSRW(&g_cv, &g_mx, (DWORD)(ms > 0 ? ms : 0), 0); }
  static void cv_broadcast(void) { WakeAllConditionVariable(&g_cv); }
  static void cv_init(void) {}
#else
  #include <pthread.h>
  #include "../platform_lock.h"
  #include <time.h>
  #include <errno.h>
  static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
  static pthread_cond_t  g_cv;
  static void mx_lock(void) {                             // sezioni brevi: qualche giro prima del futex (vedi sv_mx_lock)
      for (int i = 0; i < SV_MX_SPINS; i++) { if (pthread_mutex_trylock(&g_mx) == 0) return; sv_cpu_relax(); }
      pthread_mutex_lock(&g_mx);
  }
  static void mx_unlock(void) { pthread_mutex_unlock(&g_mx); }
  static void cv_init(void) {
      pthread_condattr_t a;
      pthread_condattr_init(&a);
  #if !defined(__APPLE__)
      pthread_condattr_setclock(&a, CLOCK_MONOTONIC);     // l'ora di sistema che cambia non allunga le attese
  #endif
      pthread_cond_init(&g_cv, &a);
      pthread_condattr_destroy(&a);
  }
  static void cv_wait_ms(int ms) {
      if (ms <= 0) return;
      struct timespec ts;
  #if !defined(__APPLE__)
      clock_gettime(CLOCK_MONOTONIC, &ts);
  #else
      clock_gettime(CLOCK_REALTIME, &ts);
  #endif
      ts.tv_sec  += ms / 1000;
      ts.tv_nsec += (long)(ms % 1000) * 1000000L;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&g_cv, &g_mx, &ts);
  }
  static void cv_broadcast(void) { pthread_cond_broadcast(&g_cv); }
#endif

typedef struct { const void* owner; uint8_t mode; } LkHolder;

typedef struct {
    int       db;
    uint32_t  hv;                     // hash di (db, tabella): posizione nell'indice g_hix
    char      table[LK_NAME_MAX];
    LkHolder* h;
    int       nh, caph;
} LkEntry;

// attesa in corso: owner aspetta i lock req (tutti), in coda col numero ticket
typedef struct {
    const void*        owner;
    unsigned long long ticket;
    LkReq*             req;
    int                n;
} LkWait;

static LkEntry* g_e;
static int      g_ne, g_cape;
static LkWait*  g_w;
static int      g_nw, g_capw;
static bool     g_ready;
static unsigned long long g_ticket;          // ultimo numero d'ordine dato
static unsigned long long g_seq;             // cambia a ogni rilascio di un lock (sveglia chi aspetta)
static unsigned long long g_sess_seq;        // cambia quando una sessione esce dal motore (lk_notify)
static unsigned long long g_lk_waits, g_lk_deadlocks;

void lk_init(void) {
    if (g_ready) return;
    cv_init();
    g_ready = true;
}

// Indice hash di g_e (indirizzamento aperto, sondaggio lineare): slot = posizione in g_e + 1, 0 = vuoto.
// Una transazione con molti lock di riga (10.000 INSERT in un BEGIN) rendeva quadratica la ricerca lineare.
// La cancellazione sposta indietro gli slot successivi (niente lapidi), così l'indice resta denso.
static int*     g_hix;
static uint32_t g_hcap;                      // potenza di 2, almeno il doppio delle voci

static uint32_t lk_hash(int db, const char* table) {
    uint32_t h = 2166136261u ^ (uint32_t)db;
    for (const unsigned char* p = (const unsigned char*)table; *p; p++) { h ^= *p; h *= 16777619u; }
    return h ^ (h >> 15);
}

static uint32_t hix_slot_of(int idx) {       // lo slot che punta a g_e[idx] (c'è sempre)
    uint32_t m = g_hcap - 1, k = g_e[idx].hv & m;
    while (g_hix[k] != idx + 1) k = (k + 1) & m;
    return k;
}

static bool hix_grow(void) {
    uint32_t nc = g_hcap ? g_hcap * 2 : 128;
    int* nx = sv_calloc(nc, sizeof(int));
    if (!nx) return false;
    free(g_hix);
    g_hix = nx;
    g_hcap = nc;
    for (int i = 0; i < g_ne; i++) {
        uint32_t k = g_e[i].hv & (nc - 1);
        while (g_hix[k]) k = (k + 1) & (nc - 1);
        g_hix[k] = i + 1;
    }
    return true;
}

// toglie g_e[idx] (senza titolari): l'ultima voce prende il suo posto. Il vettore h resta nel posto rimasto libero, per
// la prossima voce: una malloc in meno per ogni lock di riga
static void entry_remove(int idx) {
    uint32_t m = g_hcap - 1, k = hix_slot_of(idx);
    g_hix[k] = 0;
    for (uint32_t j = (k + 1) & m; g_hix[j]; j = (j + 1) & m) {       // backward shift
        uint32_t home = g_e[g_hix[j] - 1].hv & m;
        if (((j - home) & m) >= ((j - k) & m)) { g_hix[k] = g_hix[j]; g_hix[j] = 0; k = j; }
    }
    int last = g_ne - 1;
    if (idx != last) {
        g_hix[hix_slot_of(last)] = idx + 1;
        LkHolder* h = g_e[idx].h;
        int caph = g_e[idx].caph;
        g_e[idx] = g_e[last];
        g_e[last].h = h;
        g_e[last].caph = caph;
    }
    g_ne--;
}

static LkEntry* find(int db, const char* table, bool create) {
    uint32_t hv = lk_hash(db, table);
    if (g_hcap) {
        uint32_t m = g_hcap - 1;
        for (uint32_t k = hv & m; g_hix[k]; k = (k + 1) & m) {
            LkEntry* e = &g_e[g_hix[k] - 1];
            if (e->hv == hv && e->db == db && !strcmp(e->table, table)) return e;
        }
    }
    if (!create) return NULL;
    if ((uint32_t)(g_ne + 1) * 2 > g_hcap && !hix_grow()) return NULL;
    if (g_ne >= g_cape) {
        int nc = g_cape ? g_cape * 2 : 64;
        LkEntry* ne = sv_realloc(g_e, sizeof(LkEntry) * (size_t)nc);
        if (!ne) return NULL;
        memset(ne + g_cape, 0, sizeof(LkEntry) * (size_t)(nc - g_cape));
        g_e = ne;
        g_cape = nc;
    }
    int idx = g_ne++;
    LkEntry* e = &g_e[idx];
    e->nh = 0;                               // (h e caph: quelli lasciati da entry_remove, o zero)
    e->db = db;
    e->hv = hv;
    sv_strlcpy(e->table, sizeof(e->table), table);
    uint32_t m = g_hcap - 1, k = hv & m;
    while (g_hix[k]) k = (k + 1) & m;
    g_hix[k] = idx + 1;
    return e;
}

static uint8_t held_mode(const LkEntry* e, const void* owner) {
    for (int i = 0; e && i < e->nh; i++) if (e->h[i].owner == owner) return e->h[i].mode;
    return 0;
}

// P1.18: modi a bit. X è in conflitto con tutto; S con IX (chi legge tutta la tabella non deve vedere righe di una
// transazione aperta: legge la versione confermata); IX con IX no (righe diverse: i lock delle righe lo decidono)
// titolari con un modo di scrittura (X o IX): letto senza mutex da lk_conflicts. Sale solo col motore in esclusiva
// (lk_acquire / lk_try degli statement), quindi chi legge col motore in lettura e vede 0 può non controllare altro
#include <stdatomic.h>
static atomic_int g_nwriters;
#define LK_W (LK_X | LK_IX)

static bool conflicts(uint8_t a, uint8_t b) {
    if ((a | b) & LK_X) return true;
    return ((a & LK_S) && (b & LK_IX)) || ((a & LK_IX) && (b & LK_S));
}
bool lk_covers(uint8_t held, uint8_t req) { return (held & LK_X) || (held & req) == req; }

static LkWait* wait_of(const void* owner) {
    for (int i = 0; i < g_nw; i++) if (g_w[i].owner == owner) return &g_w[i];
    return NULL;
}

static void drop_wait(const void* owner) {
    for (int i = 0; i < g_nw; i++)
        if (g_w[i].owner == owner) { free(g_w[i].req); g_w[i] = g_w[--g_nw]; return; }
}

// registra (o aggiorna) l'attesa di owner; il numero d'ordine resta quello della prima volta
static LkWait* set_wait(const void* owner, const LkReq* req, int n, bool* is_new) {
    LkWait* w = wait_of(owner);
    *is_new = w == NULL;
    if (!w) {
        if (g_nw >= g_capw) {
            int nc = g_capw ? g_capw * 2 : 16;
            LkWait* nw = sv_realloc(g_w, sizeof(LkWait) * (size_t)nc);
            if (!nw) return NULL;
            g_w = nw;
            g_capw = nc;
        }
        w = &g_w[g_nw++];
        memset(w, 0, sizeof(*w));
        w->owner = owner;
        w->ticket = ++g_ticket;
    }
    LkReq* copy = malloc(sizeof(LkReq) * (size_t)(n > 0 ? n : 1));
    if (copy) {
        memcpy(copy, req, sizeof(LkReq) * (size_t)n);
        free(w->req);
        w->req = copy;
        w->n = n;
    }
    return w;
}

// chi impedisce a owner (in coda con my_ticket, 0 = non ancora in coda: dietro a tutti) di prendere q:
// i titolari in conflitto e, se owner non tiene già la tabella, chi è in coda prima di lui in conflitto.
// cb(o) per ognuno; ritorna il numero trovato
typedef void (*BlockerFn)(const void* o, void* ud);
static int blockers_of(const void* owner, unsigned long long my_ticket, const LkReq* q, BlockerFn cb, void* ud) {
    int k = 0;
    LkEntry* e = find(q->db, q->table, false);
    uint8_t mine = held_mode(e, owner);
    if (lk_covers(mine, q->mode)) return 0;              // già suo (anche S dentro X)
    for (int j = 0; e && j < e->nh; j++) {
        if (e->h[j].owner == owner || !conflicts(q->mode, e->h[j].mode)) continue;
        k++;
        if (cb) cb(e->h[j].owner, ud);
    }
    if (mine) return k;                                  // conversione S -> X: non si mette in coda
    for (int i = 0; i < g_nw; i++) {
        const LkWait* w = &g_w[i];
        if (w->owner == owner || (my_ticket && w->ticket >= my_ticket)) continue;
        for (int r = 0; r < w->n; r++)
            if (w->req[r].db == q->db && !strcmp(w->req[r].table, q->table) && conflicts(q->mode, w->req[r].mode)) {
                k++;
                if (cb) cb(w->owner, ud);
                break;
            }
    }
    return k;
}

static bool all_free(const void* owner, unsigned long long my_ticket, const LkReq* req, int n) {
    for (int i = 0; i < n; i++) if (blockers_of(owner, my_ticket, &req[i], NULL, NULL)) return false;
    return true;
}

static bool grant(LkEntry* e, const void* owner, uint8_t mode) {
    for (int i = 0; i < e->nh; i++)
        if (e->h[i].owner == owner) {
            if (!(e->h[i].mode & LK_W) && (mode & LK_W)) atomic_fetch_add(&g_nwriters, 1);
            e->h[i].mode |= mode;
            return true;
        }   // S -> X, IX + S
    if (e->nh >= e->caph) {
        int nc = e->caph ? e->caph * 2 : 4;
        LkHolder* nh = sv_realloc(e->h, sizeof(LkHolder) * (size_t)nc);
        if (!nh) return false;
        e->h = nh;
        e->caph = nc;
    }
    e->h[e->nh].owner = owner;
    e->h[e->nh].mode = mode;
    if (mode & LK_W) atomic_fetch_add(&g_nwriters, 1);
    e->nh++;
    return true;
}

static bool take_all(const void* owner, const LkReq* req, int n) {
    for (int i = 0; i < n; i++) {
        LkEntry* e = find(req[i].db, req[i].table, true);
        if (!e || !grant(e, owner, req[i].mode)) return false;
    }
    return true;
}

// ── rilevamento dei deadlock: visita del grafo "aspetta" partendo da chi blocca owner ──
typedef struct {
    const void** stack;
    int          ns, caps;
    const void** seen;
    int          nseen, capseen;
    bool         oom;
} Walk;

static bool push_unique(const void*** arr, int* n, int* cap, const void* o) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 32;
        const void** na = realloc((void*)*arr, sizeof(void*) * (size_t)nc);
        if (!na) return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*n)++] = o;
    return true;
}

static void walk_visit(const void* o, void* ud) {
    Walk* w = ud;
    for (int i = 0; i < w->nseen; i++) if (w->seen[i] == o) return;
    if (!push_unique(&w->seen, &w->nseen, &w->capseen, o) || !push_unique(&w->stack, &w->ns, &w->caps, o)) w->oom = true;
}

// owner, che aspetterebbe req, chiuderebbe un ciclo? (tutti i nodi raggiungibili, ognuno una volta)
static bool would_deadlock(const void* owner, unsigned long long my_ticket, const LkReq* req, int n) {
    Walk w = {0};
    for (int i = 0; i < n; i++) blockers_of(owner, my_ticket, &req[i], walk_visit, &w);
    bool cycle = false;
    while (w.ns > 0 && !cycle && !w.oom) {
        const void* o = w.stack[--w.ns];
        if (o == owner) { cycle = true; break; }
        const LkWait* ow = wait_of(o);
        if (!ow) continue;                               // o non aspetta nessuno: il ramo finisce
        for (int r = 0; r < ow->n; r++) blockers_of(o, ow->ticket, &ow->req[r], walk_visit, &w);
    }
    for (int i = 0; i < w.nseen && !cycle; i++) if (w.seen[i] == owner) cycle = true;
    free((void*)w.stack);
    free((void*)w.seen);
    return cycle;
}

void lk_stats(unsigned long long* waits, unsigned long long* deadlocks) {
    mx_lock();
    *waits = g_lk_waits;
    *deadlocks = g_lk_deadlocks;
    mx_unlock();
}

int lk_acquire(const void* owner, const LkReq* req, int n) {
    if (n <= 0) return LK_GRANTED;
    mx_lock();
    LkWait* w = wait_of(owner);
    unsigned long long ticket = w ? w->ticket : 0;
    int r;
    if (all_free(owner, ticket ? ticket : ~0ULL, req, n)) {
        r = take_all(owner, req, n) ? LK_GRANTED : LK_WAIT;
        if (r == LK_GRANTED && w) { drop_wait(owner); g_seq++; cv_broadcast(); }   // la coda è avanzata
    } else if (would_deadlock(owner, ticket ? ticket : ~0ULL, req, n)) {
        if (w) { drop_wait(owner); g_seq++; cv_broadcast(); }
        g_lk_deadlocks++;
        r = LK_DEADLOCK;
    } else {
        bool is_new = false;
        set_wait(owner, req, n, &is_new);
        if (is_new) g_lk_waits++;                        // un'attesa conta una volta, non a ogni nuovo tentativo
        r = LK_WAIT;
    }
    mx_unlock();
    return r;
}

bool lk_try(const void* owner, const LkReq* req, int n) {
    if (n <= 0) return true;
    mx_lock();
    bool ok = all_free(owner, ~0ULL, req, n) && take_all(owner, req, n);   // dietro a chi è in coda
    mx_unlock();
    return ok;
}

void lk_cancel_wait(const void* owner) {
    mx_lock();
    if (wait_of(owner)) { drop_wait(owner); g_seq++; cv_broadcast(); }
    mx_unlock();
}

// ── lock con nome (AUD-8: prima GET_LOCK rispondeva sempre 1, nessuna mutua esclusione) ──
typedef struct { char name[65]; const void* owner; int count; } LkNamed;
static LkNamed* g_nl;
static int g_nnl, g_capnl;

static int nl_find(const char* name) {                // (con g_mx) i nomi non distinguono maiuscole, come MySQL
    for (int i = 0; i < g_nnl; i++) if (!strcasecmp(g_nl[i].name, name)) return i;
    return -1;
}

int lk_named_get(const void* owner, const char* name) {
    if (!name || !name[0] || strlen(name) > 64) return -1;
    mx_lock();
    int r, i = nl_find(name);
    if (i >= 0) {
        if (g_nl[i].owner == owner) { g_nl[i].count++; r = 1; }   // la stessa sessione: rientrante
        else r = 0;
    } else {
        if (g_nnl == g_capnl) {
            int nc = g_capnl ? g_capnl * 2 : 8;
            LkNamed* nv = realloc(g_nl, sizeof(LkNamed) * (size_t)nc);
            if (!nv) { mx_unlock(); return -1; }
            g_nl = nv;
            g_capnl = nc;
        }
        sv_strlcpy(g_nl[g_nnl].name, sizeof(g_nl[g_nnl].name), name);
        g_nl[g_nnl].owner = owner;
        g_nl[g_nnl].count = 1;
        g_nnl++;
        r = 1;
    }
    mx_unlock();
    return r;
}

int lk_named_release(const void* owner, const char* name) {
    if (!name) return -1;
    mx_lock();
    int r, i = nl_find(name);
    if (i < 0) r = -1;
    else if (g_nl[i].owner != owner) r = 0;
    else {
        if (--g_nl[i].count == 0) { g_nl[i] = g_nl[--g_nnl]; g_seq++; cv_broadcast(); }
        r = 1;
    }
    mx_unlock();
    return r;
}

const void* lk_named_holder(const char* name) {
    if (!name) return NULL;
    mx_lock();
    int i = nl_find(name);
    const void* o = i >= 0 ? g_nl[i].owner : NULL;
    mx_unlock();
    return o;
}

int lk_named_release_all(const void* owner) {
    mx_lock();
    int n = 0;
    for (int i = 0; i < g_nnl; ) {
        if (g_nl[i].owner == owner) { n += g_nl[i].count; g_nl[i] = g_nl[--g_nnl]; }
        else i++;
    }
    if (n) { g_seq++; cv_broadcast(); }
    mx_unlock();
    return n;
}

void lk_reset(void) {
    mx_lock();
    g_nnl = 0;
    for (int i = 0; i < g_cape; i++) { free(g_e[i].h); g_e[i].h = NULL; g_e[i].caph = 0; }
    g_ne = 0;
    if (g_hix) memset(g_hix, 0, sizeof(int) * g_hcap);
    atomic_store(&g_nwriters, 0);
    for (int i = 0; i < g_nw; i++) free(g_w[i].req);
    g_nw = 0;
    g_seq++;
    cv_broadcast();
    mx_unlock();
}

void lk_release_all(const void* owner) {
    mx_lock();
    bool changed = false;
    for (int i = 0; i < g_ne; ) {
        LkEntry* e = &g_e[i];
        for (int j = 0; j < e->nh; ) {
            if (e->h[j].owner == owner) {
                if (e->h[j].mode & LK_W) atomic_fetch_sub(&g_nwriters, 1);
                e->h[j] = e->h[--e->nh];
                changed = true;
            }
            else j++;
        }
        if (e->nh == 0) entry_remove(i);
        else i++;
    }
    if (wait_of(owner)) { drop_wait(owner); changed = true; }
    if (changed) { g_seq++; cv_broadcast(); }
    mx_unlock();
}

void lk_release(const void* owner, const LkReq* req, int n) {
    mx_lock();
    bool changed = false;
    for (int i = 0; i < n; i++) {
        LkEntry* e = find(req[i].db, req[i].table, false);
        for (int j = 0; e && j < e->nh; j++)
            if (e->h[j].owner == owner) {
                if (e->h[j].mode & LK_W) atomic_fetch_sub(&g_nwriters, 1);
                e->h[j] = e->h[--e->nh];
                changed = true;
                break;
            }
        if (e && e->nh == 0) entry_remove((int)(e - g_e));
    }
    if (changed) { g_seq++; cv_broadcast(); }
    mx_unlock();
}

void lk_modes(const void* owner, const LkReq* req, int n, uint8_t* out) {
    mx_lock();
    for (int i = 0; i < n; i++) out[i] = held_mode(find(req[i].db, req[i].table, false), owner);
    mx_unlock();
}

void lk_release_reads(const void* owner, const LkReq* req, int n, const uint8_t* prior) {
    mx_lock();
    bool changed = false;
    for (int i = 0; i < n; i++) {
        if (req[i].db < 0) continue;                     // il lock globale
        if (prior[i] && (prior[i] & LK_S)) continue;     // S tenuto prima di questo statement
        LkEntry* e = find(req[i].db, req[i].table, false);
        for (int j = 0; e && !prior[i] && j < e->nh; j++)
            if (e->h[j].owner == owner) {
                if (e->h[j].mode == LK_S) { e->h[j] = e->h[--e->nh]; changed = true; }
                break;
            }
        // P1.18: S preso da questo statement sopra un IX di prima (riga scritte in questa transazione): torna IX
        for (int j = 0; e && prior[i] && !(prior[i] & LK_S) && j < e->nh; j++)
            if (e->h[j].owner == owner) {
                if ((e->h[j].mode & LK_S) && !(e->h[j].mode & LK_X)) { e->h[j].mode = prior[i]; changed = true; }
                break;
            }
        if (e && e->nh == 0) entry_remove((int)(e - g_e));
    }
    if (changed) { g_seq++; cv_broadcast(); }
    mx_unlock();
}

unsigned long long lk_seq(void) {
    mx_lock();
    unsigned long long s = g_seq;
    mx_unlock();
    return s;
}

void lk_notify(void) {
    mx_lock();
    g_sess_seq++;
    cv_broadcast();
    mx_unlock();
}

unsigned long long lk_sess_seq(void) {
    mx_lock();
    unsigned long long s = g_sess_seq;
    mx_unlock();
    return s;
}

bool lk_wait_sess(unsigned long long seen, int max_ms) {
    mx_lock();
    if (g_sess_seq == seen) cv_wait_ms(max_ms);
    bool changed = g_sess_seq != seen;
    mx_unlock();
    return changed;
}

bool lk_wait_change(unsigned long long seen, int max_ms) {
    mx_lock();
    if (g_seq == seen) cv_wait_ms(max_ms);
    bool changed = g_seq != seen;
    mx_unlock();
    return changed;
}

int lk_count(const void* owner) {
    mx_lock();
    int n = 0;
    for (int i = 0; i < g_ne; i++) for (int j = 0; j < g_e[i].nh; j++) if (g_e[i].h[j].owner == owner) n++;
    mx_unlock();
    return n;
}

static void first_blocker(const void* o, void* ud) { const void** p = ud; if (!*p) *p = o; }

const void* lk_blocker(const void* owner, const LkReq* req, int n) {
    mx_lock();
    const void* b = NULL;
    LkWait* w = wait_of(owner);
    for (int i = 0; i < n && !b; i++) blockers_of(owner, w ? w->ticket : ~0ULL, &req[i], first_blocker, &b);
    mx_unlock();
    return b;
}

bool lk_conflicts(const LkReq* req, int n) {
    if (atomic_load(&g_nwriters) == 0) return false;   // nessuna scrittura aperta: il caso comune, senza mutex
    mx_lock();
    bool c = false;
    for (int i = 0; i < n && !c; i++) {
        LkEntry* e = find(req[i].db, req[i].table, false);
        for (int j = 0; e && j < e->nh && !c; j++) c = conflicts(req[i].mode, e->h[j].mode);
    }
    mx_unlock();
    return c;
}

int lk_holders(int db, const char* table, const void* except, uint8_t mode, const void** out, int max) {
    mx_lock();
    int n = 0;
    LkEntry* e = find(db, table, false);
    for (int j = 0; e && j < e->nh; j++)
        if (e->h[j].owner != except && conflicts(mode, e->h[j].mode)) { if (n < max) out[n] = e->h[j].owner; n++; }
    mx_unlock();
    return n;
}

const void* lk_x_holder(int db, const char* table, const void* except) {
    mx_lock();
    const void* o = NULL;
    LkEntry* e = find(db, table, false);
    for (int j = 0; e && j < e->nh && !o; j++)
        if (e->h[j].owner != except && e->h[j].mode == LK_X) o = e->h[j].owner;
    mx_unlock();
    return o;
}

// ── group commit (P1.20) ────────────────────────────────────────
// Chi conferma scrive il record COMMIT nel file del log col motore in esclusiva, poi esce dal motore e aspetta qui
// che il log sia su disco fin dalla sua posizione. Il primo che trova nessun fsync in corso fa da leader: un solo
// fsync per tutto ciò che è già scritto nel file (anche i COMMIT degli altri), poi sveglia tutti; chi ha scritto
// dopo l'inizio di quell'fsync ne aspetta un altro. Prima ogni COMMIT faceva il suo fsync tenendo il motore.
// Mutex e variabile di condizione propri (separati da quelli dei lock delle tabelle).
#ifdef _WIN32
  static SRWLOCK            g_gmx = SRWLOCK_INIT;
  static CONDITION_VARIABLE g_gcv = CONDITION_VARIABLE_INIT;
  static void gmx_lock(void)   { AcquireSRWLockExclusive(&g_gmx); }
  static void gmx_unlock(void) { ReleaseSRWLockExclusive(&g_gmx); }
  static void gcv_wait_ms(int ms) { SleepConditionVariableSRW(&g_gcv, &g_gmx, (DWORD)(ms > 0 ? ms : 0), 0); }
  static void gcv_broadcast(void) { WakeAllConditionVariable(&g_gcv); }
  static void gcv_init(void) {}
#else
  static pthread_mutex_t g_gmx = PTHREAD_MUTEX_INITIALIZER;
  static pthread_cond_t  g_gcv;
  static bool            g_gcv_ready;
  static void gmx_lock(void)   { pthread_mutex_lock(&g_gmx); }
  static void gmx_unlock(void) { pthread_mutex_unlock(&g_gmx); }
  static void gcv_init(void) {
      pthread_condattr_t a;
      pthread_condattr_init(&a);
  #if !defined(__APPLE__)
      pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
  #endif
      pthread_cond_init(&g_gcv, &a);
      pthread_condattr_destroy(&a);
  }
  static void gcv_wait_ms(int ms) {
      struct timespec ts;
  #if !defined(__APPLE__)
      clock_gettime(CLOCK_MONOTONIC, &ts);
  #else
      clock_gettime(CLOCK_REALTIME, &ts);
  #endif
      ts.tv_sec  += ms / 1000;
      ts.tv_nsec += (long)(ms % 1000) * 1000000L;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&g_gcv, &g_gmx, &ts);
  }
  static void gcv_broadcast(void) { pthread_cond_broadcast(&g_gcv); }
#endif

static int64_t  g_gc_written, g_gc_synced;   // posizioni nel file del log: scritto (write) / su disco (fsync)
static uint64_t g_gc_epoch;                  // il file del log è stato riscritto (checkpoint): posizioni da capo
static bool     g_gc_leader, g_gc_hold, g_gc_failed;
static int      g_gc_fd = -1;
static unsigned long long g_gc_fsyncs, g_gc_waits;

void gc_init(int fd, int64_t pos) {
#ifndef _WIN32
    if (!g_gcv_ready) { gcv_init(); g_gcv_ready = true; }
#else
    gcv_init();
#endif
    gmx_lock();
    g_gc_fd = fd;
    g_gc_written = g_gc_synced = pos;
    g_gc_epoch++;
    g_gc_leader = g_gc_hold = g_gc_failed = false;
    gcv_broadcast();
    gmx_unlock();
}

uint64_t gc_note_written(int64_t pos) {
    gmx_lock();
    if (pos > g_gc_written) g_gc_written = pos;
    uint64_t ep = g_gc_epoch;
    gmx_unlock();
    return ep;
}

void gc_note_synced(int64_t pos) {
    gmx_lock();
    if (pos > g_gc_written) g_gc_written = pos;
    if (pos > g_gc_synced) g_gc_synced = pos;
    gcv_broadcast();
    gmx_unlock();
}

void gc_hold(void) {
    gmx_lock();
    g_gc_hold = true;                          // nessun leader nuovo
    while (g_gc_leader) gcv_wait_ms(50);       // l'fsync in corso finisce prima che il file cambi
    gmx_unlock();
}

void gc_release(int fd, int64_t pos) {
    gmx_lock();
    g_gc_fd = fd;
    g_gc_written = g_gc_synced = pos;           // il file nuovo è già su disco (il checkpoint l'ha sincronizzato)
    g_gc_epoch++;
    g_gc_hold = false;
    gcv_broadcast();
    gmx_unlock();
}

bool gc_wait(int64_t target, uint64_t epoch, int (*sync_fn)(int fd)) {
    bool ok = false;
    gmx_lock();
    g_gc_waits++;
    for (;;) {
        if (epoch != g_gc_epoch) { ok = !g_gc_failed; break; }   // il checkpoint ha sincronizzato tutto
        if (g_gc_synced >= target) { ok = true; break; }
        if (g_gc_failed) break;
        if (!g_gc_leader && !g_gc_hold) {
            g_gc_leader = true;
            int64_t upto = g_gc_written;
            uint64_t ep = g_gc_epoch;
            int fd = g_gc_fd;
            gmx_unlock();
            int rc = sync_fn(fd);
            gmx_lock();
            g_gc_leader = false;
            g_gc_fsyncs++;
            if (ep == g_gc_epoch) {
                if (rc == 0) { if (upto > g_gc_synced) g_gc_synced = upto; }
                else g_gc_failed = true;               // definitivo, come wal->failed
            }
            gcv_broadcast();
        } else gcv_wait_ms(50);
    }
    gmx_unlock();
    return ok;
}

void gc_stats(unsigned long long* fsyncs, unsigned long long* waits) {
    gmx_lock();
    *fsyncs = g_gc_fsyncs;
    *waits = g_gc_waits;
    gmx_unlock();
}


// ── P4.1: thread di sfondo (pianificatore degli eventi) ──
#ifdef _WIN32
  static SRWLOCK            g_bmx = SRWLOCK_INIT;
  static CONDITION_VARIABLE g_bcv = CONDITION_VARIABLE_INIT;
  static void bmx_lock(void)   { AcquireSRWLockExclusive(&g_bmx); }
  static void bmx_unlock(void) { ReleaseSRWLockExclusive(&g_bmx); }
  static void bcv_wait_ms(int ms) { SleepConditionVariableSRW(&g_bcv, &g_bmx, (DWORD)(ms > 0 ? ms : 0), 0); }
  static void bcv_broadcast(void) { WakeAllConditionVariable(&g_bcv); }
  struct BgThread { HANDLE h; void (*fn)(void*); void* arg; };
  static DWORD WINAPI bg_entry(LPVOID p) { struct BgThread* t = p; t->fn(t->arg); return 0; }
  BgThread* bg_thread_start(void (*fn)(void*), void* arg) {
      struct BgThread* t = calloc(1, sizeof(*t));
      if (!t) return NULL;
      t->fn = fn; t->arg = arg;
      t->h = CreateThread(NULL, 16u << 20, bg_entry, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
      if (!t->h) { free(t); return NULL; }
      return t;
  }
  void bg_thread_join(BgThread* t) { if (!t) return; WaitForSingleObject(t->h, INFINITE); CloseHandle(t->h); free(t); }
#else
  static pthread_mutex_t g_bmx = PTHREAD_MUTEX_INITIALIZER;
  static pthread_cond_t  g_bcv = PTHREAD_COND_INITIALIZER;   // (orologio di sistema: attese di un secondo al massimo)
  static void bmx_lock(void)   { pthread_mutex_lock(&g_bmx); }
  static void bmx_unlock(void) { pthread_mutex_unlock(&g_bmx); }
  static void bcv_wait_ms(int ms) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec  += ms / 1000;
      ts.tv_nsec += (long)(ms % 1000) * 1000000L;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&g_bcv, &g_bmx, &ts);
  }
  static void bcv_broadcast(void) { pthread_cond_broadcast(&g_bcv); }
  struct BgThread { pthread_t id; void (*fn)(void*); void* arg; };
  static void* bg_entry(void* p) { struct BgThread* t = p; t->fn(t->arg); return NULL; }
  BgThread* bg_thread_start(void (*fn)(void*), void* arg) {
      struct BgThread* t = calloc(1, sizeof(*t));
      if (!t) return NULL;
      t->fn = fn; t->arg = arg;
      pthread_attr_t a;
      pthread_attr_init(&a);
      pthread_attr_setstacksize(&a, 16u << 20);           // le routine annidate usano lo stack (come i thread del server)
      int rc = pthread_create(&t->id, &a, bg_entry, t);
      pthread_attr_destroy(&a);
      if (rc) { free(t); return NULL; }
      return t;
  }
  void bg_thread_join(BgThread* t) { if (!t) return; pthread_join(t->id, NULL); free(t); }
#endif

static bool g_bg_pending;
void bg_wait(int ms) {
    bmx_lock();
    if (!g_bg_pending && ms > 0) bcv_wait_ms(ms);
    g_bg_pending = false;
    bmx_unlock();
}
void bg_wake(void) {
    bmx_lock();
    g_bg_pending = true;
    bcv_broadcast();
    bmx_unlock();
}
