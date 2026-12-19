#include "page.h"
#include "common.h"
#include "crc32c.h"
#include "platform_compat.h"
#include <string.h>
#include <stdatomic.h>
#include <stdlib.h>
#if defined(_WIN32)
  #include <windows.h>                  // prima di platform_lock.h (che altrimenti dichiara le SRWLOCK da sé)
#else
  #include <sys/mman.h>
#endif
#include "../platform_lock.h"

// ── memoria delle pagine: lastre da 1 MiB fuori dall'heap ──
// Una pagina presa con malloc (4 096 byte + intestazione) finiva in mezzo alle allocazioni di indici e righe: dopo un
// caricamento grande la memoria liberata restava al processo (5 milioni di righe: 190 MB di heap libero ma residente,
// che malloc_trim non poteva rendere perché ogni pagina libera era circondata da pagine della cache). Qui le pagine
// stanno in lastre allineate a 1 MiB; una lastra tutta libera torna al sistema (ne restano 2 di scorta)
#define SLAB_BYTES ((size_t)1 << 20)
#define SLAB_PAGES ((int)(SLAB_BYTES / sizeof(Page)))
_Static_assert(sizeof(Page) == SV_PAGE_SIZE && SLAB_BYTES % SV_PAGE_SIZE == 0, "lastre di pagine intere");
typedef struct Slab {
    uint8_t*     base;
    struct Slab* prev;                    // lista delle lastre con pagine libere
    struct Slab* next;
    bool         listed;
    int          nfree;
    uint16_t     free[SLAB_PAGES];        // pila degli indici liberi
} Slab;
static SvRwLock g_pa = SV_RWLOCK_INIT;    // usato solo in esclusiva
static Slab**   g_slabs;                  // ordinate per base (ricerca binaria in page_free)
static int      g_nslabs, g_capslabs;
static Slab*    g_partial;
static int      g_empty;                  // lastre interamente libere tenute
static long     g_slab_free_pages;        // pagine libere dentro le lastre (diagnostica)

static uint8_t* slab_map(void) {
#if defined(_WIN32)
    for (int tries = 0; tries < 8; tries++) {     // riserva il doppio, poi la sola parte allineata
        uint8_t* r = VirtualAlloc(NULL, 2 * SLAB_BYTES, MEM_RESERVE, PAGE_NOACCESS);
        if (!r) return NULL;
        uint8_t* a = (uint8_t*)(((uintptr_t)r + SLAB_BYTES - 1) & ~(uintptr_t)(SLAB_BYTES - 1));
        VirtualFree(r, 0, MEM_RELEASE);
        uint8_t* m = VirtualAlloc(a, SLAB_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (m) return m;                          // un altro thread ha preso l'indirizzo nel frattempo: si riprova
    }
    return NULL;
#else
    uint8_t* r = mmap(NULL, 2 * SLAB_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r == MAP_FAILED) return NULL;
    uint8_t* a = (uint8_t*)(((uintptr_t)r + SLAB_BYTES - 1) & ~(uintptr_t)(SLAB_BYTES - 1));
    if (a > r) munmap(r, (size_t)(a - r));
    if (a + SLAB_BYTES < r + 2 * SLAB_BYTES) munmap(a + SLAB_BYTES, (size_t)(r + 2 * SLAB_BYTES - (a + SLAB_BYTES)));
    return a;
#endif
}
static void slab_unmap(uint8_t* b) {
#if defined(_WIN32)
    VirtualFree(b, 0, MEM_RELEASE);
#else
    munmap(b, SLAB_BYTES);
#endif
}
static int slab_find(const uint8_t* base) {       // indice in g_slabs o -(posto d'inserimento) - 1
    int lo = 0, hi = g_nslabs - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (g_slabs[m]->base == base) return m;
        if (g_slabs[m]->base < base) lo = m + 1; else hi = m - 1;
    }
    return -lo - 1;
}
static void slab_link(Slab* s) {
    s->prev = NULL;
    s->next = g_partial;
    if (g_partial) g_partial->prev = s;
    g_partial = s;
    s->listed = true;
}
static void slab_unlink(Slab* s) {
    if (s->prev) s->prev->next = s->next; else g_partial = s->next;
    if (s->next) s->next->prev = s->prev;
    s->prev = s->next = NULL;
    s->listed = false;
}
static Slab* slab_new(void) {
    if (g_nslabs == g_capslabs) {
        int nc = g_capslabs ? g_capslabs * 2 : 64;
        Slab** nv = realloc(g_slabs, sizeof(Slab*) * (size_t)nc);
        if (!nv) return NULL;
        g_slabs = nv;
        g_capslabs = nc;
    }
    Slab* s = malloc(sizeof(Slab));
    if (!s) return NULL;
    if (!(s->base = slab_map())) { free(s); return NULL; }
    s->nfree = SLAB_PAGES;
    g_slab_free_pages += SLAB_PAGES;
    for (int i = 0; i < SLAB_PAGES; i++) s->free[i] = (uint16_t)(SLAB_PAGES - 1 - i);
    int at = -slab_find(s->base) - 1;
    memmove(g_slabs + at + 1, g_slabs + at, sizeof(Slab*) * (size_t)(g_nslabs - at));
    g_slabs[at] = s;
    g_nslabs++;
    g_empty++;
    slab_link(s);
    return s;
}

// con ASan le pagine restano nell'heap: un uso dopo page_free di una pagina della cache va visto
#if defined(__SANITIZE_ADDRESS__)
  #define SV_PAGE_SLABS 0
#elif defined(__has_feature)
  #if __has_feature(address_sanitizer)
    #define SV_PAGE_SLABS 0
  #endif
#endif
#ifndef SV_PAGE_SLABS
  #define SV_PAGE_SLABS 1
#endif

// buffer di una pagina (contenuto indefinito); NULL se manca memoria. Si libera con page_free
Page* page_alloc(void) {
    if (!SV_PAGE_SLABS) return malloc(sizeof(Page));
    sv_rw_wr(&g_pa);
    Slab* s = g_partial ? g_partial : slab_new();
    Page* p = NULL;
    if (s) {
        if (s->nfree == SLAB_PAGES) g_empty--;
        p = (Page*)(s->base + (size_t)s->free[--s->nfree] * sizeof(Page));
        g_slab_free_pages--;
        if (!s->nfree) slab_unlink(s);
    }
    sv_rw_wrunlock(&g_pa);
    if (!p) p = malloc(sizeof(Page));             // nessuna lastra: heap (page_free lo riconosce)
    return p;
}

void page_free(Page* p) {
    if (!p) return;
    if (!SV_PAGE_SLABS) { free(p); return; }
    uint8_t* base = (uint8_t*)((uintptr_t)p & ~(uintptr_t)(SLAB_BYTES - 1));
    sv_rw_wr(&g_pa);
    int i = slab_find(base);
    if (i < 0) { sv_rw_wrunlock(&g_pa); free(p); return; }
    Slab* s = g_slabs[i];
    s->free[s->nfree++] = (uint16_t)(((uint8_t*)p - base) / sizeof(Page));
    g_slab_free_pages++;
    if (!s->listed) slab_link(s);
    if (s->nfree == SLAB_PAGES) {
        if (g_empty >= 8) {                       // abbastanza scorta (8 MB): la lastra torna al sistema
            g_slab_free_pages -= SLAB_PAGES;
            slab_unlink(s);
            memmove(g_slabs + i, g_slabs + i + 1, sizeof(Slab*) * (size_t)(g_nslabs - i - 1));
            g_nslabs--;
            sv_rw_wrunlock(&g_pa);
            slab_unmap(s->base);
            free(s);
            return;
        }
        g_empty++;
    }
    sv_rw_wrunlock(&g_pa);
}

size_t page_alloc_free_bytes(void) {
    sv_rw_wr(&g_pa);
    size_t b = (size_t)g_slab_free_pages * sizeof(Page);
    sv_rw_wrunlock(&g_pa);
    return b;
}

// M3: a riposo la memoria delle pagine libere torna al sistema. Una lastra con qualche pagina in uso resta, ma le sue
// pagine libere si scartano (Linux: madvise, Windows: MEM_RESET e via dal working set); il contenuto di page_alloc è
// comunque indefinito
static void range_discard(uint8_t* p, size_t n) {
#if defined(_WIN32)
    VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE);
    VirtualUnlock(p, n);                          // (pagine non bloccate: fallisce, ma le toglie dal working set)
#else
    madvise(p, n, MADV_DONTNEED);
#endif
}
size_t page_alloc_release(void) {
    if (!SV_PAGE_SLABS) return 0;
    size_t freed = 0;
    Slab* dead[64];
    int nd = 0;
    sv_rw_wr(&g_pa);
    for (int i = g_nslabs - 1; i >= 0; i--) {
        Slab* s = g_slabs[i];
        if (s->nfree == SLAB_PAGES && nd < 64) {
            g_slab_free_pages -= SLAB_PAGES;
            g_empty--;
            slab_unlink(s);
            memmove(g_slabs + i, g_slabs + i + 1, sizeof(Slab*) * (size_t)(g_nslabs - i - 1));
            g_nslabs--;
            dead[nd++] = s;
            continue;
        }
        if (!s->nfree) continue;
        bool fr[SLAB_PAGES] = {0};
        for (int k = 0; k < s->nfree; k++) fr[s->free[k]] = true;
        for (int k = 0; k < SLAB_PAGES; ) {                // a tratti di pagine libere consecutive
            if (!fr[k]) { k++; continue; }
            int e = k;
            while (e < SLAB_PAGES && fr[e]) e++;
            range_discard(s->base + (size_t)k * sizeof(Page), (size_t)(e - k) * sizeof(Page));
            freed += (size_t)(e - k) * sizeof(Page);
            k = e;
        }
    }
    sv_rw_wrunlock(&g_pa);
    for (int i = 0; i < nd; i++) { slab_unmap(dead[i]->base); free(dead[i]); freed += SLAB_BYTES; }
    return freed;
}

// memoria delle lastre di pagine (diagnostica, test)
size_t page_alloc_bytes(void) {
    sv_rw_wr(&g_pa);
    size_t b = (size_t)g_nslabs * SLAB_BYTES;
    sv_rw_wrunlock(&g_pa);
    return b;
}

// scritture nel file dei dati (page_write, intestazione): bp_flush_all fa l'fsync solo se ce ne sono state dall'ultimo
static atomic_ulong g_data_writes;
unsigned long page_data_writes(void) { return atomic_load_explicit(&g_data_writes, memory_order_relaxed); }

Page* page_create(uint32_t id) {
    Page* p = page_alloc();
    if (!p) return NULL;
    memset(p, 0, sizeof(Page));
    p->page_id   = id;
    p->free_space = SV_PAGE_SIZE - SV_PAGE_HEADER_SIZE;
    p->num_slots  = 0;
    p->flags      = 0;
    p->next_page_id = 0;
    return p;
}


// CRC dei dati di una pagina su 3 flussi in parallelo (x86-64 con SSE 4.2): l'istruzione crc32 ha latenza 3 e
// throughput 1, una catena sola ne usa un terzo. I 3 stati si combinano con l'operatore "aggiungi L byte a zero"
// (lineare sullo stato grezzo del CRC), in tabelle calcolate una volta all'avvio. Stesso risultato di sv_crc32c
#define PCRC_L ((sizeof(((Page*)0)->data) / 24) * 8)          // 1 352 byte per flusso (multiplo di 8)
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
static uint32_t g_pcrc_shift[4][256];
static bool g_pcrc_ready;
static uint32_t gf2_times(const uint32_t* mat, uint32_t vec) {
    uint32_t sum = 0;
    for (int i = 0; vec; i++, vec >>= 1) if (vec & 1) sum ^= mat[i];
    return sum;
}
static void gf2_square(uint32_t* sq, const uint32_t* mat) { for (int i = 0; i < 32; i++) sq[i] = gf2_times(mat, mat[i]); }
__attribute__((constructor)) static void pcrc_init(void) {
    // operatore di un bit a zero (polinomio riflesso di CRC-32C), poi quadrati fino a 8 * PCRC_L bit
    uint32_t op[32], tmp[32], acc[32];
    op[0] = 0x82F63B78u;
    for (int i = 1; i < 32; i++) op[i] = 1u << (i - 1);
    for (int i = 0; i < 32; i++) acc[i] = 1u << i;              // identità
    size_t bits = (size_t)PCRC_L * 8;
    while (bits) {
        if (bits & 1) { for (int i = 0; i < 32; i++) tmp[i] = gf2_times(op, acc[i]); memcpy(acc, tmp, sizeof(acc)); }
        bits >>= 1;
        if (bits) { gf2_square(tmp, op); memcpy(op, tmp, sizeof(op)); }
    }
    for (int k = 0; k < 4; k++)
        for (int v = 0; v < 256; v++) g_pcrc_shift[k][v] = gf2_times(acc, (uint32_t)v << (8 * k));
    g_pcrc_ready = __builtin_cpu_supports("sse4.2");
}
static uint32_t pcrc_shift(uint32_t c) {
    return g_pcrc_shift[0][c & 0xff] ^ g_pcrc_shift[1][(c >> 8) & 0xff] ^ g_pcrc_shift[2][(c >> 16) & 0xff] ^ g_pcrc_shift[3][c >> 24];
}
__attribute__((target("sse4.2"))) static uint32_t pcrc_data3(uint32_t crc, const uint8_t* p, size_t n) {
    uint64_t a = (uint32_t)~crc, b = 0, c = 0;              // stati grezzi (b e c partono da zero)
    const uint8_t* pb = p + PCRC_L;
    const uint8_t* pc = p + 2 * PCRC_L;
    for (size_t i = 0; i < PCRC_L; i += 8) {
        uint64_t va, vb, vc;
        __builtin_memcpy(&va, p + i, 8); __builtin_memcpy(&vb, pb + i, 8); __builtin_memcpy(&vc, pc + i, 8);
        a = __builtin_ia32_crc32di(a, va);
        b = __builtin_ia32_crc32di(b, vb);
        c = __builtin_ia32_crc32di(c, vc);
    }
    uint32_t s = pcrc_shift(pcrc_shift((uint32_t)a) ^ (uint32_t)b) ^ (uint32_t)c;
    return sv_crc32c_hw(~s, p + 3 * PCRC_L, n - 3 * PCRC_L);   // il resto (16 byte)
}
#endif

static uint32_t page_crc(const Page* p) {
    uint32_t c = sv_crc32c(0, p, offsetof(Page, crc));
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    c = sv_crc32c(c, zero, 4);
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    if (g_pcrc_ready) return pcrc_data3(c, p->data, sizeof(p->data));
#endif
    return sv_crc32c(c, p->data, sizeof(p->data));
}

bool page_crc_ok(const Page* p) { return p->crc == page_crc(p); }

int page_write(Page* p, int fd) {
    p->crc = page_crc(p);                            // ogni pagina su disco ha il suo CRC
    int64_t offset = (int64_t)p->page_id * SV_PAGE_SIZE;
    atomic_fetch_add_explicit(&g_data_writes, 1, memory_order_relaxed);   // (prima della scrittura: mai contata dopo l'fsync)
    ssize_t written = sv_pwrite(fd, p, SV_PAGE_SIZE, offset);
    return (written == SV_PAGE_SIZE) ? SV_OK : SV_IO_ERROR;
}

bool page_header_read(int fd, uint64_t* next_lsn) {
    uint8_t h[28];
    if (sv_pread(fd, h, sizeof(h), 0) != (ssize_t)sizeof(h)) return false;
    if (memcmp(h, SV_DATA_MAGIC, 8)) return false;
    uint32_t fmt, psz, crc;
    memcpy(&fmt, h + 8, 4);
    memcpy(&psz, h + 12, 4);
    memcpy(&crc, h + 24, 4);
    if (fmt != SV_DATA_FORMAT || psz != SV_PAGE_SIZE || crc != sv_crc32c(0, h, 24)) return false;
    if (next_lsn) memcpy(next_lsn, h + 16, 8);
    return true;
}

int page_header_write(int fd, uint64_t next_lsn) {
    uint8_t pg[SV_PAGE_SIZE];
    memset(pg, 0, sizeof(pg));
    memcpy(pg, SV_DATA_MAGIC, 8);
    uint32_t fmt = SV_DATA_FORMAT, psz = SV_PAGE_SIZE;
    memcpy(pg + 8, &fmt, 4);
    memcpy(pg + 12, &psz, 4);
    memcpy(pg + 16, &next_lsn, 8);
    uint32_t crc = sv_crc32c(0, pg, 24);
    memcpy(pg + 24, &crc, 4);
    atomic_fetch_add_explicit(&g_data_writes, 1, memory_order_relaxed);
    return sv_pwrite(fd, pg, SV_PAGE_SIZE, 0) == SV_PAGE_SIZE ? SV_OK : SV_IO_ERROR;
}

Page* page_read(uint32_t id, int fd) {
    Page* p = page_alloc();
    if (!p) return NULL;
    int64_t offset = (int64_t)id * SV_PAGE_SIZE;
    ssize_t n = sv_pread(fd, p, SV_PAGE_SIZE, offset);
    if (n != SV_PAGE_SIZE) { page_free(p); return NULL; }
    return p;
}

bool page_validate(const Page* p, uint32_t id) {
    if (p->page_id != id) return false;                  // pagina mai scritta, o di un altro posto
    if (!page_crc_ok(p)) return false;                   // scrittura interrotta o byte cambiati sul disco
    if (p->num_slots > SV_MAX_SLOTS) return false;
    uint32_t dir = (uint32_t)p->num_slots * SV_SLOT_ENTRY_SIZE, size = (uint32_t)sizeof(p->data);
    if (dir > size || p->free_space > size - dir) return false;
    const SlotEntry* e = (const SlotEntry*)p->data;
    for (uint16_t i = 0; i < p->num_slots; i++) {
        if (e[i].length == 0) continue;
        if (e[i].offset < dir || (uint32_t)e[i].offset + e[i].length > size) return false;
    }
    return true;
}

uint16_t page_usable_space(const Page* p) {
    // spazio libero contiguo + byte delle tuple cancellate (recuperabili compattando)
    uint32_t live = 0;
    const SlotEntry* e = (const SlotEntry*)p->data;
    for (uint16_t i = 0; i < p->num_slots; i++) live += e[i].length;
    uint32_t total = (uint32_t)sizeof(p->data) - (uint32_t)p->num_slots * SV_SLOT_ENTRY_SIZE;
    return live >= total ? 0 : (uint16_t)(total - live);
}

int page_insert(Page* p, const void* data, uint16_t len) {
    uint32_t needed = (uint32_t)len + SV_SLOT_ENTRY_SIZE;
    if (p->num_slots >= SV_MAX_SLOTS) return SV_FULL;
    if (p->free_space < needed) {
        // le tuple cancellate lasciano buchi: se compattando lo spazio basta, si compatta
        // (gli slot non cambiano numero, solo posizione: i RID restano validi)
        if (page_usable_space(p) < needed) return SV_FULL;
        page_compact(p);
        if (p->free_space < needed) return SV_FULL;
    }

    // slot directory: cresce dall'inizio di data[]
    uint16_t slot_dir_size = p->num_slots * SV_SLOT_ENTRY_SIZE;

    // tuple: crescono dalla fine di data[] verso l'inizio
    uint16_t data_size = sizeof(p->data);
    // spazio usato dalle tuple già esistenti
    uint16_t used_tuple_space = data_size - p->free_space - slot_dir_size;
    uint16_t tuple_offset = data_size - used_tuple_space - len;

    // Scrivi la tuple
    memcpy(p->data + tuple_offset, data, len);

    // aggiungi la slot entry
    SlotEntry* slot = (SlotEntry*)(p->data + slot_dir_size);
    slot->offset = tuple_offset;
    slot->length = len;

    p->num_slots++;
    p->free_space = (uint16_t)(p->free_space - needed);
    p->flags |= PAGE_FLAG_DIRTY;

    return p->num_slots - 1; // Ritorna slot_id
}

void page_pop_slot(Page* p, uint16_t slot_id) {
    if (p->num_slots == 0 || slot_id != p->num_slots - 1) return;
    SlotEntry* entry = (SlotEntry*)(p->data) + slot_id;
    if (entry->length != 0) return;
    p->num_slots--;
    p->free_space = (uint16_t)(p->free_space + SV_SLOT_ENTRY_SIZE);
    p->flags |= PAGE_FLAG_DIRTY;
}

int page_revive_slot(Page* p, uint16_t slot_id, const void* data, uint16_t len) {
    if (slot_id >= p->num_slots || len == 0) return SV_NOT_FOUND;
    SlotEntry* entry = (SlotEntry*)(p->data) + slot_id;
    if (entry->length != 0) return SV_DUPLICATE;                 // già viva
    if (p->free_space < len) {
        // lo slot esiste già: serve solo lo spazio della riga (compattando, se basta)
        uint32_t live = 0;
        const SlotEntry* e = (const SlotEntry*)p->data;
        for (uint16_t i = 0; i < p->num_slots; i++) live += e[i].length;
        uint32_t total = (uint32_t)sizeof(p->data) - (uint32_t)p->num_slots * SV_SLOT_ENTRY_SIZE;
        if (live + len > total) return SV_FULL;
        page_compact(p);
        if (p->free_space < len) return SV_FULL;
    }
    uint16_t slot_dir_size = p->num_slots * SV_SLOT_ENTRY_SIZE;
    uint16_t used_tuple_space = (uint16_t)(sizeof(p->data) - p->free_space - slot_dir_size);
    uint16_t off = (uint16_t)(sizeof(p->data) - used_tuple_space - len);
    memcpy(p->data + off, data, len);
    entry = (SlotEntry*)(p->data) + slot_id;
    entry->offset = off;
    entry->length = len;
    p->free_space = (uint16_t)(p->free_space - len);
    p->flags |= PAGE_FLAG_DIRTY;
    return SV_OK;
}

int page_overwrite_slot(Page* p, uint16_t slot_id, const void* data, uint16_t len) {
    if (slot_id >= p->num_slots || len == 0) return SV_NOT_FOUND;
    SlotEntry* entry = (SlotEntry*)(p->data) + slot_id;
    if (entry->length == 0) return SV_NOT_FOUND;
    if (len > entry->length || (uint32_t)entry->offset + entry->length > sizeof(p->data)) return SV_FULL;
    memmove(p->data + entry->offset, data, len);
    entry->length = len;                                         // i byte in più restano un buco (page_compact)
    p->flags |= PAGE_FLAG_DIRTY;
    return SV_OK;
}

const void* page_get_slot(Page* p, uint16_t slot_id,
                           uint16_t* out_len) {
    if (slot_id >= p->num_slots || slot_id >= SV_MAX_SLOTS) return NULL;
    SlotEntry* entry = (SlotEntry*)(p->data) + slot_id;
    if (entry->length == 0) return NULL; // Slot eliminato
    if ((uint32_t)entry->offset + entry->length > sizeof(p->data)) return NULL;   // danneggiato
    if (out_len) *out_len = entry->length;
    return p->data + entry->offset;
}

int page_delete_slot(Page* p, uint16_t slot_id) {
    if (slot_id >= p->num_slots) return SV_NOT_FOUND;
    SlotEntry* entry = (SlotEntry*)(p->data) + slot_id;
    if (entry->length == 0) return SV_NOT_FOUND; // Già eliminato
    // Marca come eliminato (length = 0), recupera spazio solo dopo compact
    entry->length = 0;
    p->flags |= PAGE_FLAG_DIRTY;
    return SV_OK;
}

void page_compact(Page* p) {
    // Raccoglie tutte le tuple valide e le ricopia compattate
    uint8_t temp[SV_PAGE_SIZE];
    uint16_t write_pos = sizeof(p->data); // Parte dalla fine
    uint16_t nslots = p->num_slots <= SV_MAX_SLOTS ? p->num_slots : SV_MAX_SLOTS;
    uint32_t dir = (uint32_t)nslots * SV_SLOT_ENTRY_SIZE;

    for (uint16_t i = 0; i < nslots; i++) {
        SlotEntry* entry = (SlotEntry*)(p->data) + i;
        if (entry->length == 0) continue; // Slot eliminato: salta
        // pagina danneggiata (page_validate la rifiuta alla lettura): niente scritture fuori da temp
        if ((uint32_t)entry->offset + entry->length > sizeof(p->data) || entry->length > write_pos - dir) { entry->length = 0; continue; }
        write_pos -= entry->length;
        memcpy(temp + write_pos, p->data + entry->offset, entry->length);
        entry->offset = write_pos; // Aggiorna l'offset nella slot directory
    }
    // Copia le tuple compattate in data[]
    memcpy(p->data + write_pos, temp + write_pos,
           sizeof(p->data) - write_pos);
    // Ricalcola free_space
    p->free_space = (uint16_t)(write_pos - dir);
    p->flags |= PAGE_FLAG_DIRTY;
}

SlotEntry page_get_slot_entry(Page* p, uint16_t slot_id) {
    if (slot_id >= p->num_slots) return (SlotEntry){0, 0};
    return *((SlotEntry*)(p->data) + slot_id);
}