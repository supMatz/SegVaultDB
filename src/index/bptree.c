#include "bptree.h"
#include "../storage/page.h"
#include "sv_alloc.h"
#include <string.h>
#include <stdlib.h>

// ── costruzione ─────────────────────────────────────────────────

typedef struct {
    uint32_t page;
    uint16_t klen;
    char     key[BPT_MAX_KEY];
} FirstKey;                                   // prima chiave di ogni pagina di un livello

typedef struct {
    BufferPool* bp;
    uint64_t    lsn;
    uint32_t*   all;                          // pagine prese (per restituirle se qualcosa va storto)
    int         nall, capall;
    FirstKey*   lvl;                          // pagine del livello in costruzione
    int         nlvl, caplvl;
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
        !grow_any((void**)&b->lvl, &b->caplvl, b->nlvl + 1, sizeof(FirstKey))) { bp_unpin(b->bp, id, false); return false; }
    b->all[b->nall++] = id;
    p->flags = (uint16_t)(PAGE_FLAG_INDEX | (b->inner ? PAGE_FLAG_INNER : 0));
    page_set_next(p, 0);
    FirstKey* f = &b->lvl[b->nlvl++];
    f->page = id;
    f->klen = klen;
    memcpy(f->key, key, klen);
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
        FirstKey* below = b->lvl;
        int nbelow = b->nlvl;
        b->lvl = NULL;
        b->nlvl = b->caplvl = 0;
        b->inner = true;
        for (int i = 0; i < nbelow && rc == SV_OK; i++) {
            size_t len = 0;
            put16(x->rec, below[i].klen); len = 2;
            memcpy(x->rec + len, below[i].key, below[i].klen); len += below[i].klen;
            put32(x->rec + len, below[i].page); len += 4;
            if (!put(b, x->rec, (uint16_t)len, below[i].key, below[i].klen)) rc = SV_ERR;
        }
        close_page(b);
        free(below);
    }
    if (rc == SV_OK) {
        *root = b->lvl[0].page;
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
