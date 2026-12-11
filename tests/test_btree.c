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

int main(void) {
    if (overwrite_check()) { printf("FAIL: page_overwrite_slot\n"); return 1; }
    if (crc_check()) { printf("FAIL: page CRC differs from the reference CRC-32C\n"); return 1; }
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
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
