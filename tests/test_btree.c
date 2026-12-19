// Test del B+tree su disco di sola lettura (src/index/bptree.c, P1.6): costruzione da 20 000 chiavi ordinate,
// ricerca di ogni chiave e di chiavi assenti con un buffer pool piccolo (le pagine vanno e tornano dal disco),
// elenco delle pagine, rifiuto di chiavi troppo lunghe senza pagine perse, pagina danneggiata = errore.
#include "src/index/bptree.h"
#include "src/storage/buffer_pool.h"
#include "src/storage/page.h"
#include "src/storage/crc32c.h"
#include <stddef.h>
#include "src/platform_compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SV_HARNESS_TMP_ONLY
#include "harness.h"

#define N 20000

static int failures = 0, checks = 0;
static void check(int cond, const char* what, long i) {
    checks++;
    if (!cond && failures++ < 10) printf("FAIL: %s (%ld)\n", what, i);
}

// P1.15: bpt_range raccoglie le chiavi visitate (fino a stop)
typedef struct { int got[64]; int n, stop; } RangeAcc;
static bool range_acc(void* ctx, const char* key, const RID* r, int n) {
    (void)r; (void)n;
    RangeAcc* a = ctx;
    if (a->n < 64) a->got[a->n] = atoi(key + 1);
    a->n++;
    return !(a->stop && a->n >= a->stop);
}

static int g_pages;
static void count_page(void* ctx, uint32_t pid) { (void)ctx; (void)pid; g_pages++; }

// CRC di pagina su 3 flussi in parallelo (page.c) = CRC-32C byte per byte del software di riferimento
static int crc_check(void) {
    static Page pg;
    int bad = 0;
    srand(7);
    for (int t = 0; t < 2000; t++) {
        unsigned char* b = (unsigned char*)&pg;
        for (size_t i = 0; i < sizeof(pg); i++) b[i] = (unsigned char)rand();
        pg.crc = 0;
        uint32_t c = sv_crc32c_sw(0, &pg, offsetof(Page, crc));
        static const unsigned char z[4] = { 0, 0, 0, 0 };
        c = sv_crc32c_sw(c, z, 4);
        pg.crc = sv_crc32c_sw(c, pg.data, sizeof(pg.data));
        if (!page_crc_ok(&pg)) bad++;
        pg.data[t % sizeof(pg.data)] ^= 1;                    // un bit cambiato: il controllo lo vede
        if (page_crc_ok(&pg)) bad++;
    }
    return bad;
}

// UPDATE sul posto: una riga non più lunga resta agli stessi byte, i byte in più tornano con page_compact
static int overwrite_check(void) {
    Page* p = page_create(7);
    if (!p) return 1;
    int bad = 0;
    char a[100], b[60], c[120], buf[100];
    memset(a, 'a', sizeof(a)); memset(b, 'b', sizeof(b)); memset(c, 'c', sizeof(c));
    int s0 = page_insert(p, a, sizeof(a)), s1 = page_insert(p, a, sizeof(a));
    uint16_t usable = page_usable_space(p), len = 0;
    SlotEntry e0 = page_get_slot_entry(p, (uint16_t)s0);
    bad |= page_overwrite_slot(p, (uint16_t)s0, b, sizeof(b)) != SV_OK;
    const void* got = page_get_slot(p, (uint16_t)s0, &len);
    bad |= !got || len != sizeof(b) || memcmp(got, b, sizeof(b)) || page_get_slot_entry(p, (uint16_t)s0).offset != e0.offset;
    bad |= page_usable_space(p) != usable + (sizeof(a) - sizeof(b));
    bad |= page_overwrite_slot(p, (uint16_t)s0, c, sizeof(c)) != SV_FULL;      // più lunga: rifiutata
    page_delete_slot(p, (uint16_t)s1);
    bad |= page_overwrite_slot(p, (uint16_t)s1, b, sizeof(b)) != SV_NOT_FOUND; // slot non vivo
    page_compact(p);
    got = page_get_slot(p, (uint16_t)s0, &len);
    memcpy(buf, got ? got : a, len < sizeof(buf) ? len : sizeof(buf));
    bad |= !got || len != sizeof(b) || memcmp(buf, b, sizeof(b));
    bad |= p->free_space != page_usable_space(p);                               // il buco è tornato libero
    page_free(p);
    return bad;
}

// ── P1.15: bpt_apply (aggiornamento copy-on-write) contro un modello in memoria ──
#define AM 40000                                          // chiavi possibili
typedef struct { int n; RID r[4]; } AVal;                 // n = 0: chiave assente
static AVal g_model[AM];
static char g_akey[AM][200];

static void akey_init(void) {
    for (int i = 0; i < AM; i++) {
        int pad = (i * 37) % 150;                            // lunghezze diverse: pagine con numeri di voci diversi
        int l = snprintf(g_akey[i], sizeof(g_akey[i]), "a%08d", i);
        memset(g_akey[i] + l, 'x', (size_t)pad);
        g_akey[i][l + pad] = 0;
    }
}

static bool rids_eq(const RID* a, const RID* b, int n) {          // campo per campo (RID ha byte di riempimento)
    for (int q = 0; q < n; q++) if (a[q].page_id != b[q].page_id || a[q].slot_id != b[q].slot_id) return false;
    return true;
}
typedef struct { int next, bad, n; } ACmp;
static bool acmp_fn(void* ctx, const char* key, const RID* r, int n) {
    ACmp* c = ctx;
    while (c->next < AM && g_model[c->next].n == 0) c->next++;
    if (c->next >= AM || strcmp(key, g_akey[c->next]) || n != g_model[c->next].n ||
        !rids_eq(r, g_model[c->next].r, n)) { if (getenv("ADBG")) printf("diverge: got %.12s n=%d, want %.12s n=%d\n", key, n, c->next < AM ? g_akey[c->next] : "-", c->next < AM ? g_model[c->next].n : -1); c->bad++; return false; }
    c->next++;
    c->n++;
    return true;
}
// l'albero contiene esattamente le chiavi del modello
static bool tree_eq_model(BufferPool* bp, uint32_t root) {
    ACmp c = { 0, 0, 0 };
    if (!bpt_iterate(bp, root, acmp_fn, &c) || c.bad) return false;
    while (c.next < AM && g_model[c.next].n == 0) c.next++;
    return c.next == AM;
}

// tutte le chiavi presenti alla stessa profondità (albero bilanciato); -1 se no
static int tree_depth(BufferPool* bp, uint32_t root) {
    int d = -1;
    for (int i = 0; i < AM; i++) {
        if (!g_model[i].n) continue;
        RID* r = NULL; int n = 0, reads = 0;
        int f = bpt_lookup(bp, root, g_akey[i], &r, &n, &reads);
        free(r);
        if (f != 1) return -1;
        if (d < 0) d = reads; else if (d != reads) return -1;
    }
    return d < 0 ? 0 : d;                                // albero vuoto: bilanciato
}

static int tree_pages(BufferPool* bp, uint32_t root) { g_pages = 0; return bpt_pages(bp, root, count_page, NULL) ? g_pages : -1; }

static void free_list(BufferPool* bp, uint32_t* f, int nf) { for (int q = 0; q < nf; q++) bp_free_page_now(bp, f[q], 1); free(f); }

static void apply_check(void) {
    const char* path = "sv_bptree_apply.db";
    remove(path);
    int fd = sv_open(path, SV_O_RDWR | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (fd < 0) { check(0, "open apply db", 0); return; }
    BufferPool* bp = bp_create(16, fd);
    akey_init();
    memset(g_model, 0, sizeof g_model);
    uint32_t root = 0, nr = 0, *fr = NULL;
    int nf = 0, wr = 0;
    check(bpt_build(bp, NULL, 0, 1, &root, NULL) == SV_OK, "apply: empty tree", 0);
    int pages = tree_pages(bp, root);
    static BptEntry ops[AM];
    static AVal opv[AM];
    srand(4242);
    long maxw1 = 0;
    for (int round = 0; round < 400; round++) {
        // fasi: crescita, rimescolamento, svuotamento quasi completo, ricrescita, cancellazione di tutto
        int phase = round < 120 ? 0 : round < 220 ? 1 : round < 300 ? 2 : round < 380 ? 0 : 3;
        int batch = phase == 3 ? AM : (rand() % 4 == 0 ? 1 + rand() % 3 : rand() % 8 == 0 ? 500 + rand() % 1500 : 1 + rand() % 120);
        int nops = 0, start = phase == 3 ? 0 : rand() % AM;
        int step = phase == 3 ? 1 : 1 + rand() % 7;
        for (int k = 0, i = start; k < batch && i < AM; k++, i += step) {
            int put = phase == 0 ? rand() % 10 < 8 : phase == 1 ? rand() % 2 : phase == 2 ? rand() % 10 < 1 : 0;
            AVal v = { 0 };
            if (put) {
                v.n = 1 + rand() % 4;
                for (int q = 0; q < v.n; q++) v.r[q] = (RID){ (uint32_t)(round * 10 + q), (uint16_t)i };
            }
            opv[nops] = v;
            ops[nops] = (BptEntry){ g_akey[i], opv[nops].r, v.n };
            nops++;
        }
        bool snapshot = round % 25 == 0;                     // l'albero vecchio resta intero finché non si libera
        static AVal old[AM];
        if (snapshot) memcpy(old, g_model, sizeof g_model);
        int rc = bpt_apply(bp, root, ops, nops, 1, &nr, &fr, &nf, &wr);
        check(rc == SV_OK, "apply: SV_OK", round);
        if (rc != SV_OK) break;
        for (int k = 0; k < nops; k++) g_model[atoi(ops[k].key + 1)] = opv[k];
        if (snapshot && nr != root) {
            static AVal now[AM];
            memcpy(now, g_model, sizeof g_model);
            memcpy(g_model, old, sizeof g_model);
            check(tree_eq_model(bp, root), "apply: old tree unchanged", round);
            memcpy(g_model, now, sizeof g_model);
        }
        int np = tree_pages(bp, nr);
        check(np == pages + wr - nf, "apply: pages = old + written - replaced", round);
        pages = np;
        free_list(bp, fr, nf);
        root = nr;
        if (nops == 1) { if (wr > maxw1) maxw1 = wr; }
        if (round % 5 == 0 || phase == 3 || nops == 1) {
            check(tree_eq_model(bp, root), "apply: tree = model", round);
            check(tree_depth(bp, root) >= 0, "apply: balanced", round);
        }
    }
    check(tree_eq_model(bp, root) && tree_pages(bp, root) == 1, "apply: everything deleted = one empty leaf", pages);
    // carico grande, poi inserimenti singoli: poche pagine riscritte (il cammino, più uno split)
    int nops = 0;
    for (int i = 0; i < AM; i += 2) {
        g_model[i].n = 1; g_model[i].r[0] = (RID){ 7, (uint16_t)i };
        ops[nops++] = (BptEntry){ g_akey[i], g_model[i].r, 1 };
    }
    check(bpt_apply(bp, root, ops, nops, 1, &nr, &fr, &nf, &wr) == SV_OK, "apply: bulk load", nops);
    free_list(bp, fr, nf);
    root = nr;
    int depth = tree_depth(bp, root), worst = 0;
    pages = tree_pages(bp, root);
    for (int i = 1; i < AM; i += 97) {
        g_model[i].n = 1; g_model[i].r[0] = (RID){ 9, (uint16_t)i };
        BptEntry one = { g_akey[i], g_model[i].r, 1 };
        if (bpt_apply(bp, root, &one, 1, 1, &nr, &fr, &nf, &wr) != SV_OK) { check(0, "apply: single insert", i); break; }
        int np = tree_pages(bp, nr);
        check(np == pages + wr - nf, "apply: single insert page balance", i);
        pages = np;
        free_list(bp, fr, nf);
        root = nr;
        if (wr > worst) worst = wr;
    }
    check(depth > 1 && worst <= 2 * depth + 1, "apply: single insert rewrites O(depth) pages", worst);
    check(tree_eq_model(bp, root) && tree_depth(bp, root) == depth, "apply: same depth after single inserts", depth);
    // riempimento: non molto peggio di un albero ricostruito da capo
    static BptEntry all[AM];
    int na = 0;
    for (int i = 0; i < AM; i++) if (g_model[i].n) all[na++] = (BptEntry){ g_akey[i], g_model[i].r, g_model[i].n };
    uint32_t fresh = 0;
    int fpages = 0;
    check(bpt_build(bp, all, na, 1, &fresh, &fpages) == SV_OK, "apply: rebuild for comparison", na);
    check(pages <= fpages * 2 + 2, "apply: fill factor", pages);
    // rifiuti: nessuna pagina allocata, albero com'era
    int free0 = bp_free_count(bp);
    BptEntry bad2[2] = { { g_akey[5], g_model[0].r, 1 }, { g_akey[3], g_model[0].r, 1 } };
    check(bpt_apply(bp, root, bad2, 2, 1, &nr, &fr, &nf, &wr) == SV_ERR && nr == root && !fr, "apply: unsorted ops refused", 0);
    static char longk[BPT_MAX_KEY + 10];
    memset(longk, 'z', sizeof(longk) - 1);
    BptEntry bad1 = { longk, g_model[0].r, 1 };
    check(bpt_apply(bp, root, &bad1, 1, 1, &nr, &fr, &nf, &wr) == SV_FULL && nr == root, "apply: key too long refused", 0);
    check(bp_free_count(bp) == free0 && tree_eq_model(bp, root), "apply: refusals leave nothing behind", 0);
    // dopo il flush e lo svuotamento della cache l'albero si rilegge dal disco
    check(bp_flush_all(bp) == SV_OK, "apply: flush", 0);
    bp_remove_all(bp);
    check(tree_eq_model(bp, root), "apply: tree read back from disk", 0);
    printf("apply: depth %d, %d pages (rebuild %d), single insert rewrites at most %d pages\n", depth, pages, fpages, worst);
    (void)maxw1;
    bp_destroy(bp);
    sv_close(fd);
    remove(path);
}

// M3: a riposo bp_trim_cold toglie le pagine pulite non toccate (seconda possibilità col bit di CLOCK) e
// page_alloc_release rende la memoria; una pagina tolta si rilegge intatta dal disco
static void trim_check(void) {
    const char* path = "sv_bptree_trim.db";
    remove(path);
    int fd = sv_open(path, SV_O_RDWR | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (fd < 0) { check(0, "open trim db", 0); return; }
    BufferPool* bp = bp_create(4096, fd);
    enum { NP = 2000, HOT = 100 };
    static uint32_t ids[NP];
    for (int i = 0; i < NP; i++) {
        bp_new_page(bp, &ids[i]);
        Page* pg = bp_fetch(bp, ids[i]);
        pg->data[0] = (uint8_t)(i * 7);
        bp_unpin(bp, ids[i], true);
        bp_unpin(bp, ids[i], true);
    }
    check(bp_flush_all(bp) == SV_OK, "trim: flush", 0);
    BufferStats st;
    bp_stats(bp, &st);
    check(bp->num_used == NP, "trim: all cached", bp->num_used);
    bp_trim_cold(bp);                                    // prima passata: azzera i bit
    for (int i = 0; i < HOT; i++) { bp_fetch(bp, ids[i]); bp_unpin(bp, ids[i], false); }
    size_t before = page_alloc_bytes();
    int n = bp_trim_cold(bp);
    page_alloc_release();
    bp_stats(bp, &st);
    check(n >= NP - HOT - 50 && bp->num_used <= HOT + 50, "trim: cold pages dropped", bp->num_used);
    check(before == 0 || page_alloc_bytes() < before, "trim: memory released", (long)(page_alloc_bytes() >> 10));
    long misses = (long)st.misses;
    for (int i = 0; i < HOT; i++) { bp_fetch(bp, ids[i]); bp_unpin(bp, ids[i], false); }
    bp_stats(bp, &st);
    check((long)st.misses == misses, "trim: hot pages kept", (long)st.misses - misses);
    Page* pg = bp_fetch(bp, ids[1500]);
    check(pg && pg->data[0] == (uint8_t)(1500 * 7), "trim: dropped page reread", 0);
    if (pg) bp_unpin(bp, ids[1500], false);
    bp_destroy(bp);
    sv_close(fd);
    remove(path);
}

int main(void) {
    if (overwrite_check()) { printf("FAIL: page_overwrite_slot\n"); return 1; }
    if (crc_check()) { printf("FAIL: page CRC differs from the reference CRC-32C\n"); return 1; }
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    apply_check();
    trim_check();
    const char* path = "sv_bptree_test.db";
    remove(path);
    int fd = sv_open(path, SV_O_RDWR | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (fd < 0) { printf("cannot open %s\n", path); return 1; }
    BufferPool* bp = bp_create(16, fd);                 // 16 frame: quasi ogni pagina si rilegge dal disco
    static char keys[N][16];
    static RID rids[N][3];
    static BptEntry e[N];
    for (int i = 0; i < N; i++) {
        snprintf(keys[i], sizeof(keys[i]), "k%08d", i * 2);   // chiavi pari: le dispari sono assenti
        int nr = i % 7 == 0 ? 3 : 1;                         // qualche chiave con più righe (indice non unico)
        for (int k = 0; k < nr; k++) rids[i][k] = (RID){ (uint32_t)(1000 + i), (uint16_t)k };
        e[i] = (BptEntry){ keys[i], rids[i], nr };
    }
    uint32_t root = 0;
    int pages = 0;
    check(bpt_build(bp, e, N, 1, &root, &pages) == SV_OK && root, "build 20000 keys", pages);
    check(bp_flush_all(bp) == SV_OK, "flush", 0);
    long reads_max = 0;
    for (int i = 0; i < N; i++) {
        RID* r = NULL;
        int n = 0, reads = 0;
        int f = bpt_lookup(bp, root, keys[i], &r, &n, &reads);
        int want = i % 7 == 0 ? 3 : 1;
        check(f == 1 && n == want && r[0].page_id == (uint32_t)(1000 + i) && r[n - 1].slot_id == (uint16_t)(want - 1), "lookup", i);
        if (reads > reads_max) reads_max = reads;
        free(r);
        char miss[16];
        snprintf(miss, sizeof(miss), "k%08d", i * 2 + 1);
        check(bpt_lookup(bp, root, miss, &r, &n, NULL) == 0 && !r, "absent key", i);
    }
    RID* r = NULL;
    int n = 0;
    check(bpt_lookup(bp, root, "a", &r, &n, NULL) == 0, "smaller than every key", 0);
    check(bpt_lookup(bp, root, "z", &r, &n, NULL) == 0, "larger than every key", 0);
    check(reads_max <= 3, "pages read per lookup", reads_max);
    g_pages = 0;
    check(bpt_pages(bp, root, count_page, NULL) && g_pages == pages, "every page listed once", g_pages);
    // P1.15: intervalli in ordine crescente e decrescente, con e senza estremi, fermati dopo k chiavi (LIMIT)
    {
        unsigned seed = 7;
        for (int t = 0; t < 3000; t++) {
            seed = seed * 1103515245u + 12345u;
            int a = (int)((seed >> 8) % 41000) - 500, b = a + (int)((seed >> 4) % 300);
            bool desc = t & 1, nolo = t % 11 == 0, nohi = t % 13 == 0;
            int stop = t % 3 == 0 ? (int)(seed % 20) + 1 : 0;
            char lo[16], hi[16];
            snprintf(lo, sizeof(lo), "k%08d", a < 0 ? 0 : a);
            snprintf(hi, sizeof(hi), "k%08d", b < 0 ? 0 : b);
            RangeAcc acc = { {0}, 0, stop };
            bool ok = bpt_range(bp, root, nolo || a < 0 ? NULL : lo, nohi ? NULL : hi, desc, range_acc, &acc);
            // atteso: le chiavi pari fra gli estremi, nell'ordine richiesto
            int lo_v = nolo || a < 0 ? 0 : a, hi_v = nohi ? 2 * (N - 1) : (b < 0 ? 0 : b);
            int want[64], nw = 0, total = 0;
            for (int i = 0; i < N; i++) {
                int k = desc ? 2 * (N - 1 - i) : 2 * i;
                if (k < lo_v || k > hi_v) continue;
                if (stop && total >= stop) break;
                if (nw < 64) want[nw++] = k;
                total++;
            }
            bool same = ok && acc.n == total;
            for (int i = 0; same && i < nw && i < acc.n && i < 64; i++) same = acc.got[i] == want[i];
            check(same, "range", t);
        }
    }
    // chiave troppo lunga: SV_FULL e nessuna pagina persa (tornano tutte libere)
    static char longkey[BPT_MAX_KEY + 10];
    memset(longkey, 'x', sizeof(longkey) - 1);
    BptEntry bad[2] = { { "a", rids[0], 1 }, { longkey, rids[1], 1 } };
    int free0 = bp_free_count(bp);
    uint32_t r2 = 0;
    check(bpt_build(bp, bad, 2, 1, &r2, NULL) == SV_FULL && r2 == 0, "key too long refused", 0);
    check(bp_free_count(bp) > free0, "pages of the failed build returned to the free list", bp_free_count(bp) - free0);
    // albero vuoto
    uint32_t r3 = 0;
    check(bpt_build(bp, NULL, 0, 1, &r3, NULL) == SV_OK && r3 && bpt_lookup(bp, r3, "k", &r, &n, NULL) == 0, "empty tree", 0);
    // radice che non è una pagina di indice: errore, non "assente"
    uint32_t heap_id;
    bp_new_page(bp, &heap_id);
    bp_unpin(bp, heap_id, true);
    check(bpt_lookup(bp, heap_id, "k00000000", &r, &n, NULL) == -1, "not an index page: error", 0);
    // pagina danneggiata sul disco: errore
    bp_flush_all(bp);
    bp_remove_all(bp);
    char junk[64];
    memset(junk, 0x5a, sizeof(junk));
    if (sv_pwrite(fd, junk, sizeof(junk), (int64_t)root * SV_PAGE_SIZE + 100) != (ssize_t)sizeof(junk)) {}
    check(bpt_lookup(bp, root, "k00000000", &r, &n, NULL) == -1, "damaged root page: error", 0);
    bp_destroy(bp);
    sv_close(fd);
    remove(path);
    if (failures) { printf("bptree: %d of %d checks FAILED\n", failures, checks); return 1; }
    printf("OK: B+tree with %d keys in %d pages, at most %ld page reads per lookup (%d checks)\n", N, pages, reads_max, checks);
    return 0;
}
