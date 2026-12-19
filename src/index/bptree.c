#include "bptree.h"
#include "../storage/page.h"
#include "sv_alloc.h"
#include <string.h>
#include <stdlib.h>

// ── costruzione ─────────────────────────────────────────────────

typedef struct {
    BufferPool* bp;
    uint64_t    lsn;
    uint32_t*   all;                          // pagine prese (per restituirle se qualcosa va storto)
    int         nall, capall;
    uint8_t*    lvl;                          // pagine del livello in costruzione: [pagina u32][klen u16][chiave], impacchettate
    size_t      lvlb, caplvlb;                // (prima 248 byte per pagina: 32 MB su un indice da 12 M chiavi)
    int         nlvl;
    Page*       cur;
    uint32_t    cur_id;
    bool        inner;
} Builder;

static bool grow_any(void** v, int* cap, int need, size_t elem) {
    if (need <= *cap) return true;
    int nc = *cap ? *cap * 2 : 64;
    while (nc < need) nc *= 2;
    void* nv = sv_try_realloc(*v, elem * (size_t)nc);
    if (!nv) return false;
    *v = nv;
    *cap = nc;
    return true;
}

static bool grow_bytes(uint8_t** v, size_t* cap, size_t need) {
    if (need <= *cap) return true;
    size_t nc = *cap ? *cap * 2 : 4096;
    while (nc < need) nc *= 2;
    uint8_t* nv = sv_try_realloc(*v, nc);
    if (!nv) return false;
    *v = nv;
    *cap = nc;
    return true;
}

static void close_page(Builder* b) {
    if (!b->cur) return;
    bp_unpin(b->bp, b->cur_id, true);
    b->cur = NULL;
}

// pagina nuova del livello, con la sua prima chiave
static bool open_page(Builder* b, const char* key, uint16_t klen) {
    close_page(b);
    uint32_t id;
    if (bp_new_page(b->bp, &id) != SV_OK) return false;
    Page* p = bp_fetch(b->bp, id);
    bp_unpin(b->bp, id, false);                  // il pin di bp_new_page (resta quello di bp_fetch)
    if (!p) return false;
    if (!grow_any((void**)&b->all, &b->capall, b->nall + 1, sizeof(uint32_t)) ||
        !grow_bytes(&b->lvl, &b->caplvlb, b->lvlb + 6 + klen)) { bp_unpin(b->bp, id, false); return false; }
    b->all[b->nall++] = id;
    p->flags = (uint16_t)(PAGE_FLAG_INDEX | (b->inner ? PAGE_FLAG_INNER : 0));
    page_set_next(p, 0);
    uint8_t* f = b->lvl + b->lvlb;
    memcpy(f, &id, 4);
    memcpy(f + 4, &klen, 2);
    memcpy(f + 6, key, klen);
    b->lvlb += 6 + (size_t)klen;
    b->nlvl++;
    b->cur = p;
    b->cur_id = id;
    return true;
}

// una voce nella pagina corrente, o in una nuova se non c'è posto
static bool put(Builder* b, const uint8_t* rec, uint16_t len, const char* key, uint16_t klen) {
    if (b->cur && page_insert(b->cur, rec, len) >= 0) return true;
    if (!open_page(b, key, klen)) return false;
    return page_insert(b->cur, rec, len) >= 0;
}

static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// costruzione in streaming (P1.21): le voci arrivano una alla volta in ordine di chiave; in memoria solo la pagina
// corrente e la prima chiave di ogni pagina (non tutte le voci, come serviva prima a bpt_build)
struct BptBuilder {
    Builder  b;
    uint8_t* rec;
    int      rc;
};

BptBuilder* bpt_builder_new(BufferPool* bp, uint64_t lsn) {
    BptBuilder* x = sv_try_calloc(1, sizeof(BptBuilder));
    if (!x) return NULL;
    x->rec = sv_try_malloc(4 + BPT_MAX_KEY + 6 * BPT_MAX_RIDS + 8);
    if (!x->rec) { free(x); return NULL; }
    x->b.bp = bp;
    x->b.lsn = lsn;
    x->rc = SV_OK;
    return x;
}

int bpt_builder_add(BptBuilder* x, const char* key, const RID* rids, int n) {
    if (x->rc != SV_OK) return x->rc;
    if (n <= 0) return SV_OK;                                    // chiave senza righe (cancellate)
    size_t kl = strlen(key);
    if (kl > BPT_MAX_KEY || n > BPT_MAX_RIDS) return x->rc = SV_FULL;
    uint8_t* rec = x->rec;
    size_t len = 0;
    put16(rec, (uint16_t)kl); len = 2;
    memcpy(rec + len, key, kl); len += kl;
    put16(rec + len, (uint16_t)n); len += 2;
    for (int k = 0; k < n; k++) { put32(rec + len, rids[k].page_id); put16(rec + len + 4, rids[k].slot_id); len += 6; }
    if (!put(&x->b, rec, (uint16_t)len, key, (uint16_t)kl)) x->rc = SV_ERR;
    return x->rc;
}

static void builder_drop(BptBuilder* x) {
    close_page(&x->b);
    for (int i = 0; i < x->b.nall; i++) bp_free_page_now(x->b.bp, x->b.all[i], x->b.lsn);
}

int bpt_builder_finish(BptBuilder* x, uint32_t* root, int* pages) {
    *root = 0;
    if (pages) *pages = 0;
    Builder* b = &x->b;
    int rc = x->rc;
    if (rc == SV_OK && b->nlvl == 0 && !open_page(b, "", 0)) rc = SV_ERR;   // nessuna chiave: una foglia vuota
    close_page(b);
    // livelli interni, finché ne resta una pagina sola
    while (rc == SV_OK && b->nlvl > 1) {
        uint8_t* below = b->lvl;
        int nbelow = b->nlvl;
        const uint8_t* f = below;
        b->lvl = NULL;
        b->nlvl = 0;
        b->lvlb = b->caplvlb = 0;
        b->inner = true;
        for (int i = 0; i < nbelow && rc == SV_OK; i++) {
            uint32_t pg; uint16_t kl;
            memcpy(&pg, f, 4); memcpy(&kl, f + 4, 2);
            const char* key = (const char*)f + 6;
            f += 6 + (size_t)kl;
            size_t len = 0;
            put16(x->rec, kl); len = 2;
            memcpy(x->rec + len, key, kl); len += kl;
            put32(x->rec + len, pg); len += 4;
            if (!put(b, x->rec, (uint16_t)len, key, kl)) rc = SV_ERR;
        }
        close_page(b);
        free(below);
    }
    if (rc == SV_OK) {
        memcpy(root, b->lvl, 4);
        if (pages) *pages = b->nall;
    } else builder_drop(x);
    free(b->all);
    free(b->lvl);
    free(x->rec);
    free(x);
    return rc;
}

void bpt_builder_abort(BptBuilder* x) {
    if (!x) return;
    builder_drop(x);
    free(x->b.all);
    free(x->b.lvl);
    free(x->rec);
    free(x);
}

int bpt_build(BufferPool* bp, const BptEntry* e, int n, uint64_t lsn, uint32_t* root, int* pages) {
    *root = 0;
    if (pages) *pages = 0;
    BptBuilder* x = bpt_builder_new(bp, lsn);
    if (!x) return SV_ERR;
    for (int i = 0; i < n; i++) if (bpt_builder_add(x, e[i].key, e[i].rids, e[i].n) != SV_OK) break;
    return bpt_builder_finish(x, root, pages);
}

// ── ricerca ─────────────────────────────────────────────────────

// chiave della voce s della pagina (false = voce non valida)
static bool slot_key(Page* p, int s, const uint8_t** key, uint16_t* klen, const uint8_t** rest, uint16_t* restlen) {
    uint16_t len = 0;
    const uint8_t* d = page_get_slot(p, (uint16_t)s, &len);
    if (!d || len < 2) return false;
    uint16_t kl = get16(d);
    if ((size_t)kl + 2 > len) return false;
    *key = d + 2;
    *klen = kl;
    *rest = d + 2 + kl;
    *restlen = (uint16_t)(len - 2 - kl);
    return true;
}

static int key_cmp(const uint8_t* a, uint16_t al, const char* b, size_t bl) {
    size_t m = al < bl ? al : bl;
    int c = memcmp(a, b, m);
    if (c) return c;
    return al < bl ? -1 : al > bl;
}

int bpt_lookup(BufferPool* bp, uint32_t root, const char* key, RID** rids, int* n, int* reads) {
    *rids = NULL;
    *n = 0;
    if (reads) *reads = 0;
    size_t kl = strlen(key);
    uint32_t pid = root;
    for (int depth = 0; depth < 16 && pid; depth++) {
        Page* p = bp_fetch(bp, pid);
        if (!p) return -1;
        if (reads) (*reads)++;
        if (!(p->flags & PAGE_FLAG_INDEX)) { bp_unpin(bp, pid, false); return -1; }
        bool inner = (p->flags & PAGE_FLAG_INNER) != 0;
        int lo = 0, hi = p->num_slots - 1, found = -1;
        const uint8_t *k, *rest;
        uint16_t klen, restlen;
        if (inner) {                               // ultima voce con chiave <= key
            while (lo <= hi) {
                int m = lo + (hi - lo) / 2;
                if (!slot_key(p, m, &k, &klen, &rest, &restlen)) { bp_unpin(bp, pid, false); return -1; }
                if (key_cmp(k, klen, key, kl) <= 0) { found = m; lo = m + 1; } else hi = m - 1;
            }
            if (found < 0) { bp_unpin(bp, pid, false); return 0; }      // più piccola di ogni chiave
            if (!slot_key(p, found, &k, &klen, &rest, &restlen) || restlen < 4) { bp_unpin(bp, pid, false); return -1; }
            uint32_t child = get32(rest);
            bp_unpin(bp, pid, false);
            pid = child;
            continue;
        }
        while (lo <= hi) {
            int m = lo + (hi - lo) / 2;
            if (!slot_key(p, m, &k, &klen, &rest, &restlen)) { bp_unpin(bp, pid, false); return -1; }
            int c = key_cmp(k, klen, key, kl);
            if (c == 0) { found = m; break; }
            if (c < 0) lo = m + 1; else hi = m - 1;
        }
        if (found < 0) { bp_unpin(bp, pid, false); return 0; }
        if (restlen < 2) { bp_unpin(bp, pid, false); return -1; }
        int nr = get16(rest);
        if (nr <= 0 || (size_t)restlen < 2 + 6 * (size_t)nr) { bp_unpin(bp, pid, false); return -1; }
        RID* r = sv_try_malloc(sizeof(RID) * (size_t)nr);
        if (!r) { bp_unpin(bp, pid, false); return -1; }
        for (int i = 0; i < nr; i++) {
            r[i].page_id = get32(rest + 2 + 6 * i);
            r[i].slot_id = get16(rest + 2 + 6 * i + 4);
        }
        bp_unpin(bp, pid, false);
        *rids = r;
        *n = nr;
        return 1;
    }
    return -1;                                     // più di 16 livelli: non è un albero scritto da qui
}

bool bpt_pages(BufferPool* bp, uint32_t root, void (*fn)(void* ctx, uint32_t page), void* ctx) {
    uint32_t* st = NULL;
    int n = 0, cap = 0;
    bool ok = grow_any((void**)&st, &cap, 1, sizeof(uint32_t));
    if (ok) st[n++] = root;
    int guard = 0;
    while (ok && n > 0 && guard++ < (1 << 24)) {
        uint32_t pid = st[--n];
        Page* p = bp_fetch(bp, pid);
        if (!p) { ok = false; break; }
        if (!(p->flags & PAGE_FLAG_INDEX)) { bp_unpin(bp, pid, false); ok = false; break; }
        if (p->flags & PAGE_FLAG_INNER) {
            for (int s = 0; s < p->num_slots && ok; s++) {
                const uint8_t *k, *rest;
                uint16_t klen, restlen;
                if (!slot_key(p, s, &k, &klen, &rest, &restlen) || restlen < 4) { ok = false; break; }
                if (!grow_any((void**)&st, &cap, n + 1, sizeof(uint32_t))) { ok = false; break; }
                st[n++] = get32(rest);
            }
        }
        bp_unpin(bp, pid, false);
        fn(ctx, pid);
    }
    free(st);
    return ok;
}

// ── visita in ordine ────────────────────────────────────────────

static int iter_page(BufferPool* bp, uint32_t pid, int depth, bool (*fn)(void*, const char*, const RID*, int), void* ctx) {
    if (depth > 16) return -1;
    Page* p = bp_fetch(bp, pid);
    if (!p) return -1;
    if (!(p->flags & PAGE_FLAG_INDEX)) { bp_unpin(bp, pid, false); return -1; }
    int rc = 1;
    if (p->flags & PAGE_FLAG_INNER) {
        int ns = p->num_slots;
        uint32_t* kids = sv_try_malloc(sizeof(uint32_t) * (size_t)(ns ? ns : 1));
        if (!kids) { bp_unpin(bp, pid, false); return -1; }
        for (int s = 0; s < ns; s++) {
            const uint8_t *k, *rest;
            uint16_t klen, restlen;
            if (!slot_key(p, s, &k, &klen, &rest, &restlen) || restlen < 4) { rc = -1; break; }
            kids[s] = get32(rest);
        }
        bp_unpin(bp, pid, false);                 // i figli si visitano senza tenere il padre
        for (int s = 0; s < ns && rc == 1; s++) rc = iter_page(bp, kids[s], depth + 1, fn, ctx);
        free(kids);
        return rc;
    }
    char key[BPT_MAX_KEY + 1];
    RID* r = NULL;
    int cap = 0;
    for (int s = 0; s < p->num_slots && rc == 1; s++) {
        const uint8_t *k, *rest;
        uint16_t klen, restlen;
        if (!slot_key(p, s, &k, &klen, &rest, &restlen) || klen > BPT_MAX_KEY || restlen < 2) { rc = -1; break; }
        int nr = get16(rest);
        if (nr < 0 || (size_t)restlen < 2 + 6 * (size_t)nr) { rc = -1; break; }
        if (nr > cap) {
            RID* nv = sv_try_realloc(r, sizeof(RID) * (size_t)nr);
            if (!nv) { rc = -1; break; }
            r = nv;
            cap = nr;
        }
        for (int i = 0; i < nr; i++) { r[i].page_id = get32(rest + 2 + 6 * i); r[i].slot_id = get16(rest + 2 + 6 * i + 4); }
        memcpy(key, k, klen);
        key[klen] = '\0';
        if (!fn(ctx, key, r, nr)) rc = 0;
    }
    free(r);
    bp_unpin(bp, pid, false);
    return rc;
}

bool bpt_iterate(BufferPool* bp, uint32_t root, bool (*fn)(void* ctx, const char* key, const RID* rids, int n), void* ctx) {
    return iter_page(bp, root, 0, fn, ctx) >= 0;
}

// ── intervallo in ordine (P1.15): chiavi fra lo e hi (inclusi; NULL = senza limite), crescenti o decrescenti ──
// Un figlio di un nodo interno copre le chiavi da quella della sua voce (compresa) a quella della voce seguente
// (esclusa): si scende solo nei figli che possono averne nell'intervallo. fn = false: basta (LIMIT)

typedef struct { const char* lo; size_t lol; const char* hi; size_t hil; bool desc; bool (*fn)(void*, const char*, const RID*, int); void* ctx; } Range;

static int range_page(BufferPool* bp, uint32_t pid, int depth, const Range* q) {
    if (depth > 16) return -1;
    Page* p = bp_fetch(bp, pid);
    if (!p) return -1;
    if (!(p->flags & PAGE_FLAG_INDEX)) { bp_unpin(bp, pid, false); return -1; }
    int rc = 1;
    int ns = p->num_slots;
    if (p->flags & PAGE_FLAG_INNER) {
        uint32_t* kids = sv_try_malloc(sizeof(uint32_t) * (size_t)(ns ? ns : 1));
        bool* want = sv_try_malloc(sizeof(bool) * (size_t)(ns ? ns : 1));
        if (!kids || !want) { free(kids); free(want); bp_unpin(bp, pid, false); return -1; }
        for (int s = 0; s < ns && rc == 1; s++) {
            const uint8_t *k, *rest;
            uint16_t klen, restlen;
            if (!slot_key(p, s, &k, &klen, &rest, &restlen) || restlen < 4) { rc = -1; break; }
            kids[s] = get32(rest);
            want[s] = !(q->hi && s > 0 && key_cmp(k, klen, q->hi, q->hil) > 0);   // prima chiave del figlio oltre hi
            if (q->lo && s > 0 && key_cmp(k, klen, q->lo, q->lol) <= 0) want[s - 1] = false;   // il precedente finisce prima di lo
        }
        bp_unpin(bp, pid, false);
        for (int i = 0; i < ns && rc == 1; i++) {
            int s = q->desc ? ns - 1 - i : i;
            if (want[s]) rc = range_page(bp, kids[s], depth + 1, q);
        }
        free(kids);
        free(want);
        return rc;
    }
    char key[BPT_MAX_KEY + 1];
    RID* r = NULL;
    int cap = 0;
    for (int i = 0; i < ns && rc == 1; i++) {
        int s = q->desc ? ns - 1 - i : i;
        const uint8_t *k, *rest;
        uint16_t klen, restlen;
        if (!slot_key(p, s, &k, &klen, &rest, &restlen) || klen > BPT_MAX_KEY || restlen < 2) { rc = -1; break; }
        if (q->lo && key_cmp(k, klen, q->lo, q->lol) < 0) { if (q->desc) break; continue; }
        if (q->hi && key_cmp(k, klen, q->hi, q->hil) > 0) { if (q->desc) continue; break; }
        int nr = get16(rest);
        if (nr < 0 || (size_t)restlen < 2 + 6 * (size_t)nr) { rc = -1; break; }
        if (nr > cap) {
            RID* nv = sv_try_realloc(r, sizeof(RID) * (size_t)nr);
            if (!nv) { rc = -1; break; }
            r = nv;
            cap = nr;
        }
        for (int j = 0; j < nr; j++) { r[j].page_id = get32(rest + 2 + 6 * j); r[j].slot_id = get16(rest + 2 + 6 * j + 4); }
        memcpy(key, k, klen);
        key[klen] = '\0';
        if (!q->fn(q->ctx, key, r, nr)) rc = 0;
    }
    free(r);
    bp_unpin(bp, pid, false);
    return rc;
}

bool bpt_range(BufferPool* bp, uint32_t root, const char* lo, const char* hi, bool desc,
               bool (*fn)(void* ctx, const char* key, const RID* rids, int n), void* ctx) {
    Range q = { lo, lo ? strlen(lo) : 0, hi, hi ? strlen(hi) : 0, desc, fn, ctx };
    return range_page(bp, root, 0, &q) >= 0;
}

// ── aggiornamento copy-on-write (P1.15) ─────────────────────────
// Si riscrivono solo le pagine sul cammino delle chiavi cambiate: ogni nodo toccato diventa una o più pagine nuove,
// i sottoalberi senza modifiche restano condivisi con l'albero vecchio, che non cambia mai (chi lo legge ancora
// continua a vederlo intero; un errore lascia tutto com'era, basta restituire le pagine nuove).

#define BPT_PAGE_CAP  ((size_t)(SV_PAGE_SIZE - SV_PAGE_HEADER_SIZE))
#define BPT_UNDERFLOW (BPT_PAGE_CAP / 4)                 // un gruppo riscritto sotto questa soglia assorbe un vicino

typedef struct {                                         // voci copiate (foglia o interne), in ordine di chiave
    uint8_t*  buf;
    int       nb, capb;
    int*      off;
    int       n, cap;
    size_t    bytes;                                     // spazio che occupano in una pagina (voce + slot)
} Recs;

static void recs_free(Recs* r) { free(r->buf); free(r->off); memset(r, 0, sizeof *r); }
static uint16_t recs_len(const Recs* r, int i) { return (uint16_t)((i + 1 < r->n ? r->off[i + 1] : r->nb) - r->off[i]); }
static const uint8_t* recs_at(const Recs* r, int i) { return r->buf + r->off[i]; }

static bool recs_add(Recs* r, const uint8_t* rec, uint16_t len) {
    if (!grow_any((void**)&r->buf, &r->capb, r->nb + len, 1) ||
        !grow_any((void**)&r->off, &r->cap, r->n + 1, sizeof(int))) return false;
    memcpy(r->buf + r->nb, rec, len);
    r->off[r->n++] = r->nb;
    r->nb += len;
    r->bytes += (size_t)len + SV_SLOT_ENTRY_SIZE;
    return true;
}

static void recs_pop(Recs* r) {
    r->n--;
    r->bytes -= (size_t)(r->nb - r->off[r->n]) + SV_SLOT_ENTRY_SIZE;
    r->nb = r->off[r->n];
}

// voce interna (chiave, figlio)
static bool recs_add_child(Recs* r, const uint8_t* key, uint16_t klen, uint32_t page) {
    uint8_t rec[2 + BPT_MAX_KEY + 4];
    put16(rec, klen);
    memcpy(rec + 2, key, klen);
    put32(rec + 2 + klen, page);
    return recs_add(r, rec, (uint16_t)(2 + klen + 4));
}

typedef struct {
    BufferPool*     bp;
    uint64_t        lsn;
    const BptEntry* ops;
    const size_t*   olen;
    uint32_t*       fresh;                               // pagine nuove (restituite se qualcosa va storto)
    int             nfresh, capfresh;
    uint32_t*       freed;                               // pagine dell'albero vecchio sostituite
    int             nfreed, capfreed;
    uint8_t*        rec;                                 // una voce di foglia
} Apply;

static bool apply_freed(Apply* A, uint32_t pid) {
    if (!grow_any((void**)&A->freed, &A->capfreed, A->nfreed + 1, sizeof(uint32_t))) return false;
    A->freed[A->nfreed++] = pid;
    return true;
}

static Page* apply_new_page(Apply* A, bool leaf, uint32_t* id) {
    if (!grow_any((void**)&A->fresh, &A->capfresh, A->nfresh + 1, sizeof(uint32_t))) return NULL;
    if (bp_new_page(A->bp, id) != SV_OK) return NULL;
    A->fresh[A->nfresh++] = *id;
    Page* p = bp_fetch(A->bp, *id);
    bp_unpin(A->bp, *id, false);                         // il pin di bp_new_page (resta quello di bp_fetch)
    if (!p) return NULL;
    p->flags = (uint16_t)(PAGE_FLAG_INDEX | (leaf ? 0 : PAGE_FLAG_INNER));
    page_set_next(p, 0);
    return p;
}

// distribuisce le voci su pagine nuove riempite in modo uniforme; per ogni pagina una voce (prima chiave, pagina)
// in out
static int apply_pack(Apply* A, const Recs* g, bool leaf, Recs* out) {
    if (g->n == 0) return SV_OK;
    size_t np = (g->bytes + BPT_PAGE_CAP - 1) / BPT_PAGE_CAP;
    size_t target = (g->bytes + np - 1) / np, used = 0, made = 0;
    Page* p = NULL;
    uint32_t id = 0;
    for (int k = 0; k < g->n; k++) {
        const uint8_t* r = recs_at(g, k);
        uint16_t len = recs_len(g, k);
        size_t cost = (size_t)len + SV_SLOT_ENTRY_SIZE;
        if (p && used + cost > target && made < np) { bp_unpin(A->bp, id, true); p = NULL; }
        if (p && page_insert(p, r, len) >= 0) { used += cost; continue; }
        if (p) { bp_unpin(A->bp, id, true); p = NULL; }
        if (!(p = apply_new_page(A, leaf, &id))) return SV_ERR;
        made++;
        if (page_insert(p, r, len) < 0 || !recs_add_child(out, r + 2, get16(r), id)) { bp_unpin(A->bp, id, true); return SV_ERR; }
        used = cost;
    }
    if (p) bp_unpin(A->bp, id, true);
    return SV_OK;
}

static int apply_expand(Apply* A, uint32_t pid, int depth, int a, int b, Recs* out, int* kind);

// le operazioni [*i, ...) che cadono nel figlio s (fino alla chiave del figlio seguente, esclusa)
static int ops_upto(const Apply* A, const Recs* kids, int s, int i, int b) {
    if (s + 1 >= kids->n) return b;
    const uint8_t* nk = recs_at(kids, s + 1);
    while (i < b && key_cmp(nk + 2, get16(nk), A->ops[i].key, A->olen[i]) > 0) i++;
    return i;
}

static uint32_t child_of(const Recs* kids, int s) { const uint8_t* r = recs_at(kids, s); return get32(r + 2 + get16(r)); }

// le voci del nodo pid dopo le operazioni [a, b) (foglia: le voci unite; interno: le voci dei figli, riscritti o
// condivisi), aggiunte a out. *kind: 1 foglia, 2 interno (deve essere uguale a quello già in out). Il nodo vecchio
// finisce fra le pagine sostituite
static int apply_expand(Apply* A, uint32_t pid, int depth, int a, int b, Recs* out, int* kind) {
    if (depth > 16) return SV_ERR;
    Page* p = bp_fetch(A->bp, pid);
    if (!p) return SV_ERR;
    if (!(p->flags & PAGE_FLAG_INDEX)) { bp_unpin(A->bp, pid, false); return SV_ERR; }
    bool inner = (p->flags & PAGE_FLAG_INNER) != 0;
    int k = inner ? 2 : 1;
    if (*kind && *kind != k) { bp_unpin(A->bp, pid, false); return SV_ERR; }   // livelli diversi: albero storto
    *kind = k;
    int ns = p->num_slots, rc = SV_OK;
    Recs kids = { 0 };
    for (int s = 0, j = a; (s < ns || (!inner && j < b)) && rc == SV_OK; ) {
        const uint8_t *key = NULL, *rest = NULL;
        uint16_t klen = 0, restlen = 0;
        if (s < ns) {
            if (!slot_key(p, s, &key, &klen, &rest, &restlen) || klen > BPT_MAX_KEY) { rc = SV_ERR; break; }
            if (inner ? restlen < 4 : (restlen < 2 || (size_t)restlen < 2 + 6 * (size_t)get16(rest))) { rc = SV_ERR; break; }
        }
        if (inner) {                                     // i figli si visitano dopo, senza tenere la pagina
            if (!recs_add(&kids, key - 2, (uint16_t)(2 + klen + restlen))) rc = SV_ERR;
            s++;
            continue;
        }
        int c = s >= ns ? 1 : j >= b ? -1 : key_cmp(key, klen, A->ops[j].key, A->olen[j]);
        if (c < 0) {
            if (!recs_add(out, key - 2, (uint16_t)(2 + klen + restlen))) rc = SV_ERR;
            s++;
            continue;
        }
        const BptEntry* e = &A->ops[j];
        if (e->n > 0) {                                  // la chiave entra (o prende il posto della vecchia)
            uint8_t* r = A->rec;
            size_t len = 0;
            put16(r, (uint16_t)A->olen[j]); len = 2;
            memcpy(r + len, e->key, A->olen[j]); len += A->olen[j];
            put16(r + len, (uint16_t)e->n); len += 2;
            for (int q = 0; q < e->n; q++) { put32(r + len, e->rids[q].page_id); put16(r + len + 4, e->rids[q].slot_id); len += 6; }
            if (!recs_add(out, r, (uint16_t)len)) rc = SV_ERR;
        }
        j++;
        if (c == 0) s++;
    }
    bp_unpin(A->bp, pid, false);
    if (rc == SV_OK && !apply_freed(A, pid)) rc = SV_ERR;
    if (rc != SV_OK || !inner) { recs_free(&kids); return rc; }

    bool prev_kept = false;                              // l'ultima voce di out è un figlio condiviso
    for (int s = 0, i = a; s < kids.n && rc == SV_OK; ) {
        int e = ops_upto(A, &kids, s, i, b);
        if (e == i) {                                    // figlio senza modifiche: resta condiviso
            const uint8_t* r = recs_at(&kids, s);
            if (!recs_add(out, r, recs_len(&kids, s))) rc = SV_ERR;
            prev_kept = true;
            s++;
            continue;
        }
        Recs g = { 0 };
        int gk = 0;
        rc = apply_expand(A, child_of(&kids, s), depth + 1, i, e, &g, &gk);
        i = e;
        s++;
        // gruppo troppo vuoto: assorbe i fratelli seguenti, o per l'ultimo figlio il precedente rimasto condiviso
        while (rc == SV_OK && g.n > 0 && g.bytes < BPT_UNDERFLOW && s < kids.n) {
            e = ops_upto(A, &kids, s, i, b);
            rc = apply_expand(A, child_of(&kids, s), depth + 1, i, e, &g, &gk);
            i = e;
            s++;
        }
        if (rc == SV_OK && g.n > 0 && g.bytes < BPT_UNDERFLOW && prev_kept) {
            const uint8_t* last = recs_at(out, out->n - 1);
            uint32_t prev = get32(last + 2 + get16(last));
            recs_pop(out);
            Recs h = { 0 };
            rc = apply_expand(A, prev, depth + 1, 0, 0, &h, &gk);
            for (int q = 0; q < g.n && rc == SV_OK; q++) if (!recs_add(&h, recs_at(&g, q), recs_len(&g, q))) rc = SV_ERR;
            recs_free(&g);
            g = h;
        }
        if (rc == SV_OK) rc = apply_pack(A, &g, gk == 1, out);
        recs_free(&g);
        prev_kept = false;
    }
    recs_free(&kids);
    return rc;
}

int bpt_apply(BufferPool* bp, uint32_t root, const BptEntry* ops, int nops, uint64_t lsn,
              uint32_t* newroot, uint32_t** freed, int* nfreed, int* written) {
    *newroot = root;
    *freed = NULL;
    *nfreed = 0;
    if (written) *written = 0;
    if (nops <= 0) return SV_OK;
    size_t* olen = sv_try_malloc(sizeof(size_t) * (size_t)nops);
    if (!olen) return SV_ERR;
    int rc = SV_OK;
    for (int i = 0; i < nops && rc == SV_OK; i++) {
        olen[i] = strlen(ops[i].key);
        if (olen[i] > BPT_MAX_KEY || ops[i].n > BPT_MAX_RIDS || ops[i].n < 0) rc = SV_FULL;
        else if (i > 0 && key_cmp((const uint8_t*)ops[i - 1].key, (uint16_t)olen[i - 1], ops[i].key, olen[i]) >= 0) rc = SV_ERR;
    }
    if (rc != SV_OK) { free(olen); return rc; }

    Apply A = { .bp = bp, .lsn = lsn, .ops = ops, .olen = olen };
    A.rec = sv_try_malloc(4 + BPT_MAX_KEY + 6 * BPT_MAX_RIDS + 8);
    Recs top = { 0 }, lvl = { 0 };
    int kind = 0;
    uint32_t r = 0;
    if (!A.rec) rc = SV_ERR;
    if (rc == SV_OK) rc = apply_expand(&A, root, 0, 0, nops, &top, &kind);
    if (rc == SV_OK) {
        if (kind == 2) { lvl = top; memset(&top, 0, sizeof top); }      // voci dei figli della radice: già un livello
        else rc = apply_pack(&A, &top, true, &lvl);
    }
    if (rc == SV_OK && lvl.n == 0) {                                     // nessuna chiave: una foglia vuota
        uint32_t id;
        Page* p = apply_new_page(&A, true, &id);
        if (!p) rc = SV_ERR;
        else { bp_unpin(bp, id, true); if (!recs_add_child(&lvl, (const uint8_t*)"", 0, id)) rc = SV_ERR; }
    }
    while (rc == SV_OK && lvl.n > 1) {                                   // livelli interni sopra, fino a una pagina
        Recs up = { 0 };
        rc = apply_pack(&A, &lvl, false, &up);
        recs_free(&lvl);
        lvl = up;
    }
    if (rc == SV_OK) r = child_of(&lvl, 0);
    // una radice interna con un figlio solo non serve: la radice diventa il figlio (le pagine nuove tornano subito
    // libere, quelle vecchie vanno fra le sostituite)
    for (int guard = 0; rc == SV_OK && guard < 16; guard++) {
        Page* p = bp_fetch(bp, r);
        if (!p) { rc = SV_ERR; break; }
        const uint8_t *k, *rest;
        uint16_t klen, restlen;
        bool one = (p->flags & PAGE_FLAG_INNER) && p->num_slots == 1 && slot_key(p, 0, &k, &klen, &rest, &restlen) && restlen >= 4;
        uint32_t child = one ? get32(rest) : 0;
        bp_unpin(bp, r, false);
        if (!one) break;
        int f = -1;
        for (int q = 0; q < A.nfresh; q++) if (A.fresh[q] == r) { f = q; break; }
        if (f >= 0) { A.fresh[f] = A.fresh[--A.nfresh]; bp_free_page_now(bp, r, lsn); }
        else if (!apply_freed(&A, r)) { rc = SV_ERR; break; }
        r = child;
    }
    recs_free(&top);
    recs_free(&lvl);
    free(A.rec);
    free(olen);
    if (rc != SV_OK) {
        for (int q = 0; q < A.nfresh; q++) bp_free_page_now(bp, A.fresh[q], lsn);
        free(A.fresh);
        free(A.freed);
        return rc;
    }
    *newroot = r;
    *freed = A.freed;
    *nfreed = A.nfreed;
    if (written) *written = A.nfresh;
    free(A.fresh);
    return SV_OK;
}
