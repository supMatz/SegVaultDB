/*
SCOPO: ordinamento esterno per ORDER BY senza LIMIT in streaming (P1.14).
       Le righe arrivano a blocchi con le chiavi dell'ordinamento in coda (colonne nascoste); si raccolgono in un
       "run" in memoria fino a un budget, che si ordina e si scrive su un file temporaneo. Alla fine i run si
       fondono con un heap (a più passate se sono tanti) e le righe escono in ordine, a blocchi. Con un run solo
       non si scrive nulla: si ordina in memoria.
       Stabile come l'ordinamento in memoria: a chiavi uguali vale l'ordine d'arrivo (dentro un run l'indice,
       fra run il numero del run, che cresce con l'arrivo).
*/
#include "exec_int.h"
#include "select_sort.h"
#ifdef _WIN32
// le due funzioni di kernel32 che servono, senza <windows.h>: i suoi TokenType e SRWLock urtano con gli header del motore
__declspec(dllimport) unsigned long __stdcall GetTempPathA(unsigned long n, char* buf);
__declspec(dllimport) unsigned int __stdcall GetTempFileNameA(const char* dir, const char* prefix, unsigned int u, char* out);
#endif

#define XS_FANIN 64                                  // run fusi insieme in una passata (file aperti insieme)

static size_t g_xs_budget = (size_t)32 << 20;        // byte di un run in memoria
void xsort_set_budget(size_t bytes) { g_xs_budget = bytes ? bytes : ((size_t)32 << 20); }

typedef struct { FILE* f; long long n; } XRun;

typedef struct {
    FILE*      f;
    long long  left;
    OVal*      row;                                   // riga corrente (ncols valori; i testi in sb)
    char**     sb;
    size_t*    sc;
} XReader;

struct XSort {
    int          nout, nkeys, ncols;
    int          nemit;                               // colonne date da xsort_next (nout, o ncols con le chiavi)
    const bool*  desc;
    const char*  nulls;
    ORows        run;                                 // run in memoria (testi nell'arena)
    size_t       bytes;
    XRun*        runs;
    int          nruns, caprun;
    // uscita
    bool         merging;
    int*         order;                               // (un run solo: indici ordinati di run)
    long long    pos;
    XReader*     rd;
    int          nrd;
    int*         heap;
    int          nheap;
    char         err[160];
};

// file temporaneo già cancellato (Windows: tmpfile() della msvcrt scrive nella radice del disco, spesso vietata)
static FILE* xs_tmpfile(void) {
#ifdef _WIN32
    char dir[260], name[260];                        // MAX_PATH
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "svs", 0, name)) return NULL;
    FILE* f = fopen(name, "w+bTD");                   // D: cancellato alla chiusura
#else
    FILE* f = tmpfile();
#endif
    if (f) setvbuf(f, NULL, _IOFBF, 1 << 18);
    return f;
}

// ── confronto delle chiavi (come unit_cmp di select.c: NULLS FIRST / LAST, DESC) ──
static int keys_cmp(const XSort* s, const OVal* a, const OVal* b) {
    for (int k = 0; k < s->nkeys; k++) {
        const OVal* x = &a[s->nout + k];
        const OVal* y = &b[s->nout + k];
        char nl = s->nulls ? s->nulls[k] : 0;
        if (nl && x->null != y->null) return (x->null == (nl == 'F')) ? -1 : 1;
        int c = key_cmp(x, y);
        if (c) return s->desc && s->desc[k] ? -c : c;
    }
    return 0;
}

static _Thread_local const XSort* g_xs;
static int run_cmp(const void* pa, const void* pb) {
    int ia = *(const int*)pa, ib = *(const int*)pb;
    int c = keys_cmp(g_xs, orow(&g_xs->run, ia), orow(&g_xs->run, ib));
    return c ? c : (ia < ib ? -1 : ia > ib);          // stabile
}

static int* run_sorted(XSort* s) {
    int n = s->run.nrows;
    int* o = sv_malloc(sizeof(int) * (size_t)(n ? n : 1));
    if (!o) return NULL;
    for (int i = 0; i < n; i++) o[i] = i;
    const XSort* saved = g_xs;
    g_xs = s;
    qsort(o, (size_t)n, sizeof(int), run_cmp);
    g_xs = saved;
    return o;
}

// ── formato dei run: per valore un byte di flag, poi inum e num (8 + 8) se non NULL, poi lunghezza e testo ──
static bool put_val(FILE* f, const OVal* o) {
    uint8_t fl = (uint8_t)((o->null ? 1 : 0) | (o->is_num ? 2 : 0) | (o->is_int ? 4 : 0) | (o->ci ? 8 : 0) |
                           (o->is_dec ? 16 : 0) | (o->is_unsigned ? 32 : 0) | (o->str ? 64 : 0));
    if (fputc(fl, f) == EOF) return false;
    if (o->null) return true;
    if (fwrite(&o->inum, 8, 1, f) != 1 || fwrite(&o->num, 8, 1, f) != 1) return false;
    if (!o->str) return true;
    uint32_t l = (uint32_t)strlen(o->str);
    return fwrite(&l, 4, 1, f) == 1 && (!l || fwrite(o->str, l, 1, f) == 1);
}

static bool get_val(FILE* f, OVal* o, char** sb, size_t* sc) {
    int fl = fgetc(f);
    if (fl == EOF) return false;
    memset(o, 0, sizeof(*o));
    o->null = fl & 1; o->is_num = (fl & 2) != 0; o->is_int = (fl & 4) != 0; o->ci = (fl & 8) != 0;
    o->is_dec = (fl & 16) != 0; o->is_unsigned = (fl & 32) != 0;
    if (o->null) return true;
    if (fread(&o->inum, 8, 1, f) != 1 || fread(&o->num, 8, 1, f) != 1) return false;
    if (!(fl & 64)) return true;
    uint32_t l;
    if (fread(&l, 4, 1, f) != 1) return false;
    if ((size_t)l + 1 > *sc) {
        size_t nc = (size_t)l + 1 > 64 ? (size_t)l + 1 : 64;
        char* nb = sv_realloc(*sb, nc);
        if (!nb) return false;
        *sb = nb;
        *sc = nc;
    }
    if (l && fread(*sb, l, 1, f) != 1) return false;
    (*sb)[l] = '\0';
    o->str = *sb;
    return true;
}

static bool add_run(XSort* s, FILE* f, long long n) {
    if (s->nruns >= s->caprun) {
        int nc = s->caprun ? s->caprun * 2 : 16;
        XRun* nr = sv_realloc(s->runs, sizeof(XRun) * (size_t)nc);
        if (!nr) return false;
        s->runs = nr;
        s->caprun = nc;
    }
    s->runs[s->nruns].f = f;
    s->runs[s->nruns].n = n;
    s->nruns++;
    return true;
}

// il run in memoria ordinato su un file nuovo
static bool spill(XSort* s) {
    if (!s->run.nrows) return true;
    int* o = run_sorted(s);
    FILE* f = o ? xs_tmpfile() : NULL;
    bool ok = f != NULL;
    for (int i = 0; ok && i < s->run.nrows; i++) {
        const OVal* r = orow(&s->run, o[i]);
        for (int j = 0; ok && j < s->ncols; j++) ok = put_val(f, &r[j]);
    }
    free(o);
    if (ok) ok = fflush(f) == 0 && add_run(s, f, s->run.nrows);
    if (!ok) {
        if (f) fclose(f);
        snprintf(s->err, sizeof(s->err), "%s", o ? "Could not write the temporary sort file" : "Out of memory");
        return false;
    }
    orows_free(&s->run);
    s->run.sarena = true;
    s->bytes = 0;
    return true;
}

XSort* xsort_new(int nout, int nkeys, const bool* desc, const char* nulls) {
    XSort* s = sv_calloc(1, sizeof(XSort));
    if (!s) return NULL;
    s->nout = nout;
    s->nkeys = nkeys;
    s->ncols = nout + nkeys;
    s->nemit = nout;
    s->desc = desc;
    s->nulls = nulls;
    s->run.ncols = s->ncols;
    s->run.sarena = true;
    return s;
}

void xsort_keep_keys(XSort* s) { s->nemit = s->ncols; }

const char* xsort_error(const XSort* s) { return s->err[0] ? s->err : "Out of memory"; }

bool xsort_add(XSort* s, ORows* blk) {
    for (int i = 0; i < blk->nrows; i++) {
        const OVal* r = orow(blk, i);
        size_t b = sizeof(OVal) * (size_t)s->ncols;
        for (int j = 0; j < s->ncols; j++) if (r[j].str) b += strlen(r[j].str) + 9;
        if (s->run.nrows && s->bytes + b > g_xs_budget && !spill(s)) return false;
        if (!rows_append(&s->run, blk, i)) { snprintf(s->err, sizeof(s->err), "Out of memory"); return false; }
        s->bytes += b;
    }
    return true;
}

// ── fusione ──
static bool reader_next(XSort* s, XReader* r) {
    if (r->left <= 0) return false;
    for (int j = 0; j < s->ncols; j++)
        if (!get_val(r->f, &r->row[j], &r->sb[j], &r->sc[j])) {
            snprintf(s->err, sizeof(s->err), "Could not read the temporary sort file");
            r->left = -1;
            return false;
        }
    r->left--;
    return true;
}

static bool heap_less(const XSort* s, int a, int b) {
    int c = keys_cmp(s, s->rd[a].row, s->rd[b].row);
    return c ? c < 0 : a < b;                        // a chiavi uguali il run arrivato prima
}

static void heap_down(XSort* s, int i) {
    for (;;) {
        int l = 2 * i + 1, r = l + 1, m = i;
        if (l < s->nheap && heap_less(s, s->heap[l], s->heap[m])) m = l;
        if (r < s->nheap && heap_less(s, s->heap[r], s->heap[m])) m = r;
        if (m == i) return;
        int t = s->heap[i]; s->heap[i] = s->heap[m]; s->heap[m] = t;
        i = m;
    }
}

static void readers_close(XSort* s) {
    for (int i = 0; i < s->nrd; i++) {
        XReader* r = &s->rd[i];
        if (r->f) fclose(r->f);
        for (int j = 0; r->sb && j < s->ncols; j++) free(r->sb[j]);
        free(r->sb); free(r->sc); free(r->row);
    }
    free(s->rd); free(s->heap);
    s->rd = NULL; s->heap = NULL; s->nrd = s->nheap = 0;
}

// apre i run [from, from + k) per la fusione (i file passano ai lettori)
static bool readers_open(XSort* s, int from, int k) {
    s->rd = sv_calloc((size_t)k, sizeof(XReader));
    s->heap = sv_malloc(sizeof(int) * (size_t)k);
    if (!s->rd || !s->heap) { snprintf(s->err, sizeof(s->err), "Out of memory"); return false; }
    s->nrd = k;
    for (int i = 0; i < k; i++) {
        XReader* r = &s->rd[i];
        r->f = s->runs[from + i].f;
        s->runs[from + i].f = NULL;
        r->left = s->runs[from + i].n;
        r->row = sv_calloc((size_t)s->ncols, sizeof(OVal));
        r->sb = sv_calloc((size_t)s->ncols, sizeof(char*));
        r->sc = sv_calloc((size_t)s->ncols, sizeof(size_t));
        if (!r->row || !r->sb || !r->sc) { snprintf(s->err, sizeof(s->err), "Out of memory"); return false; }
        if (fseek(r->f, 0, SEEK_SET) != 0) { snprintf(s->err, sizeof(s->err), "Could not read the temporary sort file"); return false; }
        if (reader_next(s, r)) s->heap[s->nheap++] = i;
        else if (r->left < 0) return false;
    }
    for (int i = s->nheap / 2 - 1; i >= 0; i--) heap_down(s, i);
    return true;
}

// la riga più piccola dei lettori (NULL = finiti); dopo l'uso, heap_advance
static const OVal* heap_top(const XSort* s) { return s->nheap ? s->rd[s->heap[0]].row : NULL; }

static bool heap_advance(XSort* s) {
    XReader* r = &s->rd[s->heap[0]];
    if (!reader_next(s, r)) {
        if (r->left < 0) return false;
        s->heap[0] = s->heap[--s->nheap];
    }
    if (s->nheap) heap_down(s, 0);
    return true;
}

// una passata: i run a gruppi di XS_FANIN diventano un run ciascuno, nello stesso ordine
static bool merge_pass(XSort* s) {
    XRun* old = s->runs;
    int nold = s->nruns;
    s->runs = NULL;
    s->nruns = s->caprun = 0;
    bool ok = true;
    for (int g = 0; ok && g < nold; g += XS_FANIN) {
        int k = nold - g < XS_FANIN ? nold - g : XS_FANIN;
        XRun* saved = s->runs;
        int sn = s->nruns, sc = s->caprun;
        s->runs = old; s->nruns = nold; s->caprun = nold;
        ok = readers_open(s, g, k);
        s->runs = saved; s->nruns = sn; s->caprun = sc;
        FILE* f = ok ? xs_tmpfile() : NULL;
        if (ok && !f) { snprintf(s->err, sizeof(s->err), "Could not write the temporary sort file"); ok = false; }
        long long n = 0;
        const OVal* row;
        while (ok && (row = heap_top(s)) != NULL) {
            for (int j = 0; ok && j < s->ncols; j++) ok = put_val(f, &row[j]);
            if (!ok) snprintf(s->err, sizeof(s->err), "Could not write the temporary sort file");
            n++;
            if (ok) ok = heap_advance(s);
            if (ok && (n & 4095) == 0 && sv_scan_cancelled()) { snprintf(s->err, sizeof(s->err), "Query cancelled"); ok = false; }
        }
        readers_close(s);
        if (ok) ok = fflush(f) == 0 && add_run(s, f, n);
        else if (f) fclose(f);
    }
    for (int i = 0; i < nold; i++) if (old[i].f) fclose(old[i].f);
    free(old);
    if (!ok && !s->err[0]) snprintf(s->err, sizeof(s->err), "Out of memory");
    return ok;
}

bool xsort_finish(XSort* s) {
    if (!s->nruns) {                                  // tutto in memoria
        s->order = run_sorted(s);
        if (!s->order) { snprintf(s->err, sizeof(s->err), "Out of memory"); return false; }
        return true;
    }
    if (!spill(s)) return false;
    while (s->nruns > XS_FANIN) if (!merge_pass(s)) return false;
    s->merging = true;
    return readers_open(s, 0, s->nruns);
}

static bool out_copy(ORows* out, const OVal* src, int n) {
    OVal* row = orows_add(out);
    if (!row) return false;
    for (int j = 0; j < n; j++) {
        row[j] = src[j];
        row[j].str = NULL;
        if (!src[j].str) continue;
        size_t l = strlen(src[j].str) + 1;
        char* d = arena_alloc(&out->sa, l);
        if (!d) return false;
        memcpy(d, src[j].str, l);
        row[j].str = d;
    }
    return true;
}

int xsort_next(XSort* s, ORows* out, int max) {
    out->ncols = s->nemit;
    if (!out->nrows) out->sarena = true;
    int n = 0;
    if (!s->merging) {
        while (n < max && s->pos < s->run.nrows) {
            if (!out_copy(out, orow(&s->run, s->order[s->pos]), s->nemit)) { snprintf(s->err, sizeof(s->err), "Out of memory"); return -1; }
            s->pos++;
            n++;
        }
        return n;
    }
    const OVal* row;
    while (n < max && (row = heap_top(s)) != NULL) {
        if (!out_copy(out, row, s->nemit)) { snprintf(s->err, sizeof(s->err), "Out of memory"); return -1; }
        n++;
        if (!heap_advance(s)) return -1;
    }
    return n;
}

void xsort_free(XSort* s) {
    if (!s) return;
    readers_close(s);
    for (int i = 0; i < s->nruns; i++) if (s->runs[i].f) fclose(s->runs[i].f);
    free(s->runs);
    free(s->order);
    orows_free(&s->run);
    free(s);
}
