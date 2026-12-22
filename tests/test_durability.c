// Durabilità e recupero (P0.4, P0.5, P0.6, P0.9): errori di scrittura / fsync iniettati, arresti a metà di
// ROLLBACK e a metà del recupero. Compilato con -DSV_FAULT_INJECTION: ogni write / pwrite / fsync del motore
// passa da qui.
#include "src/bridge/db_api.h"
#include "src/storage/page.h"
#include <fcntl.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include "harness.h"



// ── iniezione dei guasti ──
// fail_*: la N-esima chiamata (da adesso) fallisce con EIO; exit_*: alla N-esima il processo finisce
// subito (_exit, come un kill: niente flush, niente distruttori). 0 = spento.
static long g_fail_write, g_fail_fsync, g_exit_pwrite, g_exit_write, g_fail_pread;
static long g_fsyncs;                                       // fsync eseguiti (contatore per i test di synchronous)

static bool hit(long* c) { return *c > 0 && --*c == 0; }

// ── caduta di corrente simulata (P3.1) ──
// Con g_power attivo ogni scrittura salva il contenuto di prima (e la lunghezza del file) finché un fsync dello
// stesso file non la rende definitiva. Alla g_power_at-esima scrittura il processo scrive il diario delle
// scritture non definitive in POWER_JOURNAL e muore; power_restore() (nel genitore) le annulla dal fondo: sul
// disco resta solo quello che un fsync aveva confermato, come dopo un'interruzione di corrente.
#define POWER_JOURNAL "sv_dur_power.journal"
typedef struct { int fd; off_t off; size_t n; off_t oldsize; uint8_t* old; uint8_t* nw; } PwEntry;
static bool g_power;
static long g_power_at;
static PwEntry* g_pw;
static int g_npw, g_cappw;

static void power_note(int fd, off_t off, const void* buf, size_t n) {
    if (!g_power) return;
    if (g_npw == g_cappw) { g_cappw = g_cappw ? g_cappw * 2 : 1024; g_pw = realloc(g_pw, sizeof(PwEntry) * (size_t)g_cappw); }
    PwEntry* e = &g_pw[g_npw++];
    e->fd = fd; e->off = off; e->n = n;
    e->oldsize = lseek(fd, 0, SEEK_END);
    e->old = malloc(n ? n : 1);
    ssize_t r = pread(fd, e->old, n, off);
    if (r < 0) r = 0;
    if ((size_t)r < n) memset(e->old + r, 0, n - (size_t)r);
    e->nw = malloc(n ? n : 1);                          // il contenuto nuovo: power_restore_seed() ne rimette una parte
    memcpy(e->nw, buf, n);
}

static void power_cut(void) {                           // il diario su file, poi giù la corrente
    FILE* f = fopen(POWER_JOURNAL, "wb");
    for (int i = 0; f && i < g_npw; i++) {
        char path[1024];
#ifdef __APPLE__
        // niente /proc su macOS: il diario restava vuoto e il "ripristino" non annullava nulla
        if (fcntl(g_pw[i].fd, F_GETPATH, path) == -1) continue;
        ssize_t l = (ssize_t)strlen(path);
        if (l <= 0 || l >= 512) continue;
#else
        char link[64];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", g_pw[i].fd);
        ssize_t l = readlink(link, path, 511);
        if (l <= 0) continue;
        path[l] = 0;
#endif
        uint32_t pl = (uint32_t)l;
        int64_t off = g_pw[i].off, os = g_pw[i].oldsize;
        uint64_t n = g_pw[i].n;
        fwrite(&pl, 4, 1, f); fwrite(path, 1, pl, f); fwrite(&off, 8, 1, f); fwrite(&os, 8, 1, f); fwrite(&n, 8, 1, f);
        fwrite(g_pw[i].old, 1, (size_t)n, f);
        fwrite(g_pw[i].nw, 1, (size_t)n, f);
    }
    if (f) fclose(f);
    _exit(0);
}

// PD5: seed 0 = sul disco restano solo le scritture confermate da un fsync. Altrimenti, come un disco vero che
// riordina, di quelle non confermate ne resta una parte a caso, nell'ordine in cui sono state fatte, e alcune
// solo per i primi settori da 512 byte (scrittura strappata)
static int power_restore_seed(unsigned seed) {
    FILE* f = fopen(POWER_JOURNAL, "rb");
    if (!f) return 0;
    typedef struct { char path[512]; int64_t off, os; uint64_t n; uint8_t* old; uint8_t* nw; } E;
    E* v = NULL;
    int nv = 0, cap = 0;
    for (;;) {
        uint32_t pl;
        if (fread(&pl, 4, 1, f) != 1 || pl >= 512) break;
        if (nv == cap) { cap = cap ? cap * 2 : 256; v = realloc(v, sizeof(E) * (size_t)cap); }
        E* e = &v[nv];
        if (fread(e->path, 1, pl, f) != pl) break;
        e->path[pl] = 0;
        if (fread(&e->off, 8, 1, f) != 1 || fread(&e->os, 8, 1, f) != 1 || fread(&e->n, 8, 1, f) != 1) break;
        e->old = malloc(e->n ? e->n : 1);
        e->nw = malloc(e->n ? e->n : 1);
        if (fread(e->old, 1, (size_t)e->n, f) != e->n || fread(e->nw, 1, (size_t)e->n, f) != e->n) { free(e->old); free(e->nw); break; }
        nv++;
    }
    fclose(f);
    for (int i = nv - 1; i >= 0; i--) {                 // dal fondo: ogni scrittura torna come prima
        int fd = open(v[i].path, O_RDWR);
        if (fd >= 0) {
            if (pwrite(fd, v[i].old, (size_t)v[i].n, v[i].off) < 0) {}
            if (ftruncate(fd, v[i].os) != 0) {}
            close(fd);
        }
    }
    unsigned rs = seed;
    for (int i = 0; seed && i < nv; i++) {              // da S0 (solo il confermato) si riapplica un sottoinsieme
        if (rand_r(&rs) % 2) continue;
        uint64_t n = v[i].n;
        if (n > 512 && rand_r(&rs) % 4 == 0) n = 512 * (1 + (uint64_t)rand_r(&rs) % ((n - 1) / 512));
        int fd = open(v[i].path, O_RDWR);
        if (fd >= 0) {
            if (pwrite(fd, v[i].nw, (size_t)n, v[i].off) < 0) {}
            close(fd);
        }
    }
    for (int i = 0; i < nv; i++) { free(v[i].old); free(v[i].nw); }
    free(v);
    remove(POWER_JOURNAL);
    return nv;
}
static int power_restore(void) { return power_restore_seed(0); }

static void power_write_hook(int fd, off_t off, const void* buf, size_t n) {
    if (!g_power) return;
    if (g_power_at > 0 && --g_power_at == 0) power_cut();
    power_note(fd, off, buf, n);
}

ssize_t sv_fi_write(int fd, const void* buf, size_t count) {
    if (hit(&g_exit_write)) _exit(0);
    if (hit(&g_fail_write)) { errno = EIO; return -1; }
    if (g_power) {                                       // write(): alla posizione corrente o in fondo (O_APPEND)
        int fl = fcntl(fd, F_GETFL);
        off_t at = (fl >= 0 && (fl & O_APPEND)) ? lseek(fd, 0, SEEK_END) : lseek(fd, 0, SEEK_CUR);
        power_write_hook(fd, at, buf, count);
    }
    return write(fd, buf, count);
}
ssize_t sv_fi_pwrite(int fd, const void* buf, size_t count, off_t off) {
    if (hit(&g_exit_pwrite)) _exit(0);
    power_write_hook(fd, off, buf, count);
    return pwrite(fd, buf, count, off);
}
ssize_t sv_fi_pread(int fd, void* buf, size_t count, off_t off) {
    if (hit(&g_fail_pread)) { errno = EIO; return -1; }
    return pread(fd, buf, count, off);
}
int sv_fi_fsync(int fd) {
    if (hit(&g_fail_fsync)) { errno = EIO; return -1; }
    g_fsyncs++;
    int r = fsync(fd);
    if (r == 0 && g_power) {                             // definitive le scritture di questo file
        int k = 0;
        for (int i = 0; i < g_npw; i++) {
            if (g_pw[i].fd == fd) { free(g_pw[i].old); free(g_pw[i].nw); continue; }
            g_pw[k++] = g_pw[i];
        }
        g_npw = k;
    }
    return r;
}
// allocazioni del motore (include/sv_alloc.h): la N-esima fallisce; g_allocs le conta
static long g_fail_alloc, g_allocs;
int sv_fi_alloc_fail(void) { g_allocs++; return hit(&g_fail_alloc); }

static void faults_off(void) { g_fail_write = g_fail_fsync = g_exit_pwrite = g_exit_write = g_fail_pread = 0; }

// ── aiuti ──
static QueryResult* q(const char* sql) { return db_execute(sql); }
static bool ok(const char* sql) { QueryResult* r = q(sql); bool g = r && r->success; if (!g) printf("  (%s -> %s)\n", sql, r ? r->error : "null"); db_result_free(r); return g; }
static bool err_has(const char* sql, const char* text) { QueryResult* r = q(sql); bool g = r && !r->success && strstr(r->error, text); if (!g) printf("  (%s -> %s)\n", sql, r ? (r->success ? "ok" : r->error) : "null"); db_result_free(r); return g; }
static long long num(const char* sql) {
    QueryResult* r = q(sql);
    long long v = r && r->success && r->num_rows && !r->rows[0].cells[0].is_null ? atoll(r->rows[0].cells[0].value) : -1;
    db_result_free(r);
    return v;
}
static long long stat_num(const char* name) {               // valore numerico di SHOW STATUS
    QueryResult* r = q("SHOW STATUS");
    long long v = -1;
    for (int i = 0; r && r->success && i < r->num_rows; i++)
        if (!strcmp(r->rows[i].cells[0].value, name)) v = atoll(r->rows[i].cells[1].value);
    db_result_free(r);
    return v;
}
#ifdef __APPLE__
#include <mach/mach.h>
// macOS non ha /proc: le stesse due misure dal kernel (prima tornavano 0 e il test dello streaming falliva)
static long proc_status_kb(const char* key) {
    mach_task_basic_info_data_t ti;
    mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&ti, &n) != KERN_SUCCESS) return -1;
    if (!strcmp(key, "VmRSS:")) return (long)(ti.resident_size >> 10);
    if (!strcmp(key, "VmHWM:")) return (long)(ti.resident_size_max >> 10);
    return -1;
}
#else
static long proc_status_kb(const char* key) {
    FILE* f = fopen("/proc/self/status", "r");
    char line[256];
    long v = -1;
    while (f && fgets(line, sizeof(line), f)) if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key));
    if (f) fclose(f);
    return v;
}
#endif
static bool stream_begin(void* ud, const QueryResult* r) { (void)ud; return r->num_cols == 2; }
static bool stream_rows(void* ud, const QueryResult* r) { *(long*)ud += r->num_rows; return true; }
static void sh(const char* cmd) { if (system(cmd) != 0) { printf("command failed: %s\n", cmd); exit(1); } }

// P1.14: le righe di un risultato in un testo (una riga per riga), per confrontare streaming e risultato normale
typedef struct { char* buf; size_t len, cap; int cols; bool fail; } RowText;
static void rt_add(RowText* t, const QueryResult* r) {
    for (int i = 0; i < r->num_rows; i++)
        for (int c = 0; c < r->rows[i].num_cells; c++) {
            const Cell* ce = &r->rows[i].cells[c];
            const char* v = ce->is_null ? "\\N" : ce->value;
            size_t n = strlen(v) + 2;
            if (t->len + n + 1 > t->cap) { t->cap = (t->len + n + 1) * 2; t->buf = realloc(t->buf, t->cap); }
            t->len += (size_t)snprintf(t->buf + t->len, t->cap - t->len, "%s%c", v, c + 1 == r->rows[i].num_cells ? '\n' : '|');
        }
}
static bool rt_begin(void* ud, const QueryResult* r) { ((RowText*)ud)->cols = r->num_cols; return true; }   // le righe arrivano a rows
static bool rt_rows(void* ud, const QueryResult* r) { rt_add(ud, r); return true; }
void xsort_set_budget(size_t bytes);
void executor_set_join_budget(size_t bytes);
int executor_join_passes(void);
static int line_cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
// righe del testo in ordine (P6: il join a passate cambia l'ordine, non le righe)
static void rt_sort(RowText* t) {
    if (!t->len) return;
    size_t n = 0, k = 0;
    for (size_t i = 0; i < t->len; i++) n += t->buf[i] == '\n';
    char** v = malloc(n * sizeof(char*));
    char* out = malloc(t->len + 1);
    for (char* l = strtok(t->buf, "\n"); l; l = strtok(NULL, "\n")) v[k++] = l;
    qsort(v, k, sizeof(char*), line_cmp);
    size_t w = 0;
    for (size_t i = 0; i < k; i++) w += (size_t)sprintf(out + w, "%s\n", v[i]);
    free(v); free(t->buf);
    t->buf = out; t->len = w;
}

#define BASE  "sv_dur_base"
#define WORK  "sv_dur_work"
#define CRASH "sv_dur_crash"
#define N 600

// la copia dei dati di 1.3.0 (dal sorgente: il test gira in una cartella privata, CR-M9)
static void sh_fixture(void) {
    char cmd[1600];
    snprintf(cmd, sizeof(cmd), "rm -rf " WORK " && mkdir -p " WORK " && tar -C " WORK " -xzf '%s'",
             test_src("tests/fixtures/format1-v1.3.0.tar.gz"));
    sh(cmd);
}

// stato atteso dopo ogni prova: le N righe confermate, nessuna duplicata, valori originali
static void check_committed(const char* what, int k) {
    long long c = num("SELECT COUNT(*) FROM t"), d = num("SELECT COUNT(DISTINCT id) FROM t"), s = num("SELECT SUM(v) FROM t");
    CHECK(c == N && d == N && s == (long long)N * (N + 1) / 2, "%s (k=%d): count %lld, distinct %lld, sum %lld", what, k, c, d, s);
}


// P1.15: valori della colonna 0 uniti da '|', per confrontare la lettura dall'albero con quella normale
static void col0(const char* sql, char* out, size_t cap) {
    QueryResult* r = q(sql);
    size_t o = 0;
    out[0] = 0;
    if (!r || !r->success) { snprintf(out, cap, "ERR %s", r ? r->error : "null"); db_result_free(r); return; }
    for (int i = 0; i < r->num_rows && o + 64 < cap; i++)
        o += (size_t)snprintf(out + o, cap - o, "%s%s", i ? "|" : "", r->rows[i].cells[0].is_null ? "N" : r->rows[i].cells[0].value);
    db_result_free(r);
}
// i valori da from (contato da 0) per n, dal testo di col0
static void slice(const char* all, int from, int n, char* out, size_t cap) {
    const char* p = all;
    for (int i = 0; i < from && p; i++) { p = strchr(p, '|'); if (p) p++; }
    out[0] = 0;
    if (!p) return;
    const char* e = p;
    for (int i = 0; i < n && e; i++) { e = strchr(e, '|'); if (e && i + 1 < n) e++; }
    size_t l = e ? (size_t)(e - p) : strlen(p);
    if (l >= cap) l = cap - 1;
    memcpy(out, p, l);
    out[l] = 0;
}
// ORDER BY ... LIMIT dall'albero contro l'ordinamento di tutta la tabella (senza LIMIT: niente albero)
static void txk_order(const char* col, const char* dir, int off, int lim, const char* where) {
    static char got[4096], all[1 << 18], want[4096];
    char sql[300];
    snprintf(sql, sizeof(sql), "SELECT %s FROM txk%s%s ORDER BY %s %s LIMIT %d OFFSET %d", col, where ? " WHERE " : "", where ? where : "", col, dir, lim, off);
    col0(sql, got, sizeof(got));
    snprintf(sql, sizeof(sql), "SELECT %s FROM txk%s%s ORDER BY %s %s", col, where ? " WHERE " : "", where ? where : "", col, dir);
    col0(sql, all, sizeof(all));
    slice(all, off, lim, want, sizeof(want));
    CHECK(!strcmp(got, want), "ORDER BY %s %s LIMIT %d OFFSET %d%s%s: %s (want %s)", col, dir, lim, off, where ? " WHERE " : "", where ? where : "", got, want);
}
// intervallo (e MIN / MAX) con l'indice contro la stessa condizione letta senza (OR id < 0: niente intervallo)
static void txk_range(const char* cond) {
    char sql[400], got[256], want[256];
    snprintf(sql, sizeof(sql), "SELECT CONCAT(COUNT(*), ':', COALESCE(SUM(id), 0)) FROM txk WHERE %s", cond);
    col0(sql, got, sizeof(got));
    snprintf(sql, sizeof(sql), "SELECT CONCAT(COUNT(*), ':', COALESCE(SUM(id), 0)) FROM txk WHERE (%s) OR id < 0", cond);
    col0(sql, want, sizeof(want));
    CHECK(!strcmp(got, want) && strcmp(got, "0:0"), "range %s: %s (want %s)", cond, got, want);
}
static void txk_minmax(const char* col, const char* where) {
    char sql[300], got[256], want[256];
    static char all[1 << 18];
    for (int m = 0; m < 2; m++) {
        snprintf(sql, sizeof(sql), "SELECT %s(%s) FROM txk%s%s", m ? "MAX" : "MIN", col, where ? " WHERE " : "", where ? where : "");
        col0(sql, got, sizeof(got));
        snprintf(sql, sizeof(sql), "SELECT %s FROM txk WHERE %s IS NOT NULL%s%s ORDER BY %s %s", col, col, where ? " AND " : "", where ? where : "", col, m ? "DESC" : "");
        col0(sql, all, sizeof(all));                          // tutta la colonna ordinata: niente albero
        slice(all, 0, 1, want, sizeof(want));
        CHECK(!strcmp(got, want), "%s(%s)%s%s: %s (want %s)", m ? "MAX" : "MIN", col, where ? " WHERE " : "", where ? where : "", got, want);
    }
}
// tutti i controlli sulle chiavi di testo e su BIGINT UNSIGNED (dopo il riavvio e dopo le scritture)
static void txk_checks(bool base) {
    static const char* cols[] = { "d", "t", "s", "c" };
    for (int i = 0; i < 4; i++) {
        txk_order(cols[i], "DESC", 0, 5, NULL);
        txk_order(cols[i], "DESC", 7, 3, "id % 3 = 0");
        txk_minmax(cols[i], NULL);
        txk_minmax(cols[i], "id % 7 = 0");
    }
    for (int i = 0; i < 4; i++) if (i != 1) { txk_order(cols[i], "", 0, 4, NULL); txk_order(cols[i], "", 11, 3, NULL); }   // t ha NULL
    txk_range("d >= '2005-03-01' AND d <= '2010-06-15'");
    txk_range("d BETWEEN '2003-01-01' AND '2003-12-31'");
    txk_range("t > '2010-01-01 00:00:00' AND t < '2012-06-01 12:00:00'");
    txk_range("s >= 'B' AND s < 'c'");
    txk_range("s BETWEEN 'D0100' AND 'Z'");
    txk_range("c >= 'abete' AND c <= 'élan2000'");
    txk_range("c BETWEEN 'ZETA' AND 'zz'");
    txk_range("c > ''");
    txk_range("c < 'b'");
    txk_minmax("u", NULL);
    txk_minmax("u", "id % 7 = 0");
    txk_order("u", "DESC", 0, 4, NULL);
    txk_range("u > 9223372036854775807");
    txk_range("u BETWEEN 1000 AND 30000");
    if (!base) return;                                       // i valori fissi qui sotto: solo prima delle scritture
    char got[256];
    col0("SELECT u FROM txk ORDER BY u DESC LIMIT 3", got, sizeof(got));
    CHECK(!strcmp(got, "18446744073709551615|10000000000000000000|9223372036854775808"), "BIGINT UNSIGNED DESC LIMIT: %s", got);
    col0("SELECT MAX(u) FROM txk", got, sizeof(got));
    CHECK(!strcmp(got, "18446744073709551615"), "BIGINT UNSIGNED MAX: %s", got);
    col0("SELECT MIN(u) FROM txk WHERE u > 9000000000000000000", got, sizeof(got));
    CHECK(!strcmp(got, "9223372036854775808"), "BIGINT UNSIGNED MIN with a filter: %s", got);
    CHECK(num("SELECT COUNT(*) FROM txk WHERE u > 9223372036854775807") == 3 && num("SELECT COUNT(*) FROM txk WHERE u BETWEEN 1000 AND 3000") == 3 &&
          num("SELECT COUNT(*) FROM txk WHERE u >= 9223372036854775808 AND u < 18446744073709551615") == 2, "BIGINT UNSIGNED ranges");
}
// ── PD5: caduta di corrente con scritture riordinate e strappate ──
// Carico: 3 sessioni, 24 transazioni interlacciate (ognuna sposta un importo fra due conti della tabella della sua
// sessione e segna sé stessa con la riga 1000+t; una su sei finisce in ROLLBACK), checkpoint ogni 8 KB di log.
// Alla k-esima scrittura la corrente cade; resta una parte a caso delle scritture non confermate (seed). Dopo il
// recupero: il motore parte, ogni tabella ha ancora la somma iniziale (nessun trasferimento a metà), un ROLLBACK
// non lascia niente; con FULL ogni COMMIT riuscito c'è; con NORMAL le confermate presenti sono un prefisso
// dell'ordine dei COMMIT. Al più una transazione non riportata (il COMMIT in corso) può esserci.
#define RO_TX 24
#define RO_BASE BASE "_ro"
static void reorder_base(void) {
    sh("rm -rf " RO_BASE " && mkdir -p " RO_BASE);
    if (!db_init(RO_BASE)) return;
    ok("CREATE DATABASE d"); ok("USE d");
    for (int j = 0; j < 3; j++) {
        char q[200];
        snprintf(q, sizeof(q), "CREATE TABLE a%d (id INT PRIMARY KEY, bal INT, pad VARCHAR(200))", j);
        ok(q);
        for (int i = 0; i < 20; i++) { snprintf(q, sizeof(q), "INSERT INTO a%d VALUES (%d, 100, REPEAT('x', 150))", j, i); ok(q); }
    }
    db_shutdown();
}
// 0 = giusto, 1 = sbagliato, 2 = il carico è finito prima della k-esima scrittura
static int reorder_round(long k, unsigned seed, bool full, char* why, size_t wn) {
    why[0] = 0;
    sh("rm -rf " WORK " && cp -r " RO_BASE " " WORK);
    remove(POWER_JOURNAL);
    remove("sv_dur_commits");
    pid_t pp = fork();
    if (pp == 0) {
        if (!db_init(WORK)) _exit(2);
        db_set_checkpoint_bytes(8192);
        ok("USE d");
        ok(full ? "SET GLOBAL synchronous = FULL" : "SET GLOBAL synchronous = NORMAL");
        DbSession* ses[3];
        for (int j = 0; j < 3; j++) { ses[j] = db_session_new(); db_session_enter(ses[j]); ok("USE d"); db_session_leave(ses[j]); }
        g_power = true;
        g_power_at = k;
        int cur[3] = { -1, -1, -1 }, step[3] = { 0, 0, 0 }, next_tx = 0, done = 0;
        for (int tick = 0; done < RO_TX && tick < 10000; tick++) {
            int j = tick % 3;
            if (cur[j] < 0) { if (next_tx >= RO_TX) continue; cur[j] = next_tx++; step[j] = 0; }
            int t = cur[j], from = t % 20, to = (t * 7 + 3) % 20;
            char q[200];
            db_session_enter(ses[j]);
            switch (step[j]) {
                case 0: ok("BEGIN"); break;
                case 1: snprintf(q, sizeof(q), "UPDATE a%d SET bal = bal - %d WHERE id = %d", j, t + 1, from); ok(q); break;
                case 2: snprintf(q, sizeof(q), "UPDATE a%d SET bal = bal + %d WHERE id = %d", j, t + 1, to); ok(q); break;
                case 3: snprintf(q, sizeof(q), "INSERT INTO a%d VALUES (%d, 0, REPEAT('t', 150))", j, 1000 + t); ok(q); break;
                case 4:
                    if (t % 6 == 5) ok("ROLLBACK");
                    else if (ok("COMMIT")) {
                        FILE* cf = fopen("sv_dur_commits", "a");
                        if (cf) { fprintf(cf, "%d\n", t); fclose(cf); }
                    }
                    break;
            }
            db_session_leave(ses[j]);
            if (++step[j] == 5) { cur[j] = -1; done++; }
        }
        g_power = false;
        _exit(3);
    }
    int ps;
    waitpid(pp, &ps, 0);
    if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) { remove(POWER_JOURNAL); return 2; }
    power_restore_seed(seed);
    int order[RO_TX], nrep = 0, x;
    bool reported[RO_TX] = { false };
    FILE* cf = fopen("sv_dur_commits", "r");
    while (cf && nrep < RO_TX && fscanf(cf, "%d", &x) == 1) if (x >= 0 && x < RO_TX) { reported[x] = true; order[nrep++] = x; }
    if (cf) fclose(cf);
    if (!db_init(WORK)) { snprintf(why, wn, "restart: %.200s", db_init_error()); return 1; }
    ok("USE d");
    bool present[RO_TX];
    int extra = 0;
    for (int t = 0; t < RO_TX; t++) {
        char q[200];
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM a%d WHERE id = %d", t % 3, 1000 + t);
        long long c = num(q);
        present[t] = c == 1;
        if (c != 0 && c != 1) snprintf(why, wn, "tx %d: marker count %lld", t, c);
        if (present[t] && t % 6 == 5) snprintf(why, wn, "tx %d was rolled back but is present", t);
        if (present[t] && !reported[t]) extra++;
        if (full && reported[t] && !present[t]) snprintf(why, wn, "tx %d committed (FULL) but lost", t);
    }
    for (int j = 0; j < 3; j++) {
        char q[200];
        snprintf(q, sizeof(q), "SELECT SUM(bal) FROM a%d WHERE id < 1000", j);
        long long sum = num(q);
        if (sum != 2000) snprintf(why, wn, "table a%d: sum %lld instead of 2000 (half a transfer)", j, sum);
    }
    if (extra > 1) snprintf(why, wn, "%d unreported transactions present", extra);
    for (int i = 0, gap = 0; !full && i < nrep; i++) {
        if (!present[order[i]]) gap = 1;
        else if (gap) snprintf(why, wn, "NORMAL: commit %d present after a lost earlier commit", order[i]);
    }
    db_shutdown();
    return why[0] ? 1 : 0;
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    setvbuf(stdout, NULL, _IONBF, 0);
    sh("rm -rf " BASE " " WORK " " CRASH " && mkdir -p " BASE);
    if (!db_init(BASE)) { printf("init: %s\n", db_init_error()); return 1; }
    ok("CREATE DATABASE d");
    ok("USE d");
    ok("CREATE TABLE t (id INT PRIMARY KEY, v INT, pad VARCHAR(200))");
    ok("BEGIN");
    for (int i = 1; i <= N; i++) {
        char s[400];
        snprintf(s, sizeof(s), "INSERT INTO t VALUES (%d, %d, '%0150d')", i, i, i);
        ok(s);
    }
    ok("COMMIT");
    ok("CREATE USER perm IDENTIFIED BY 'perm-pass'");
    db_shutdown();
    {   // P2.6: i file del motore sono del solo proprietario
        const char* files[] = { BASE "/segvault.db", BASE "/segvault.cat", BASE "/users.dat" };
        for (int i = 0; i < 3; i++) {
            struct stat st;
            CHECK(stat(files[i], &st) == 0 && (st.st_mode & 077) == 0, "%s has no group / other permissions (mode %o)", files[i],
                  (unsigned)(st.st_mode & 0777));
        }
    }

    // ── 1. fsync del COMMIT non riuscito: errore, motore fermo, dopo il riavvio la transazione non c'è ──
    sh("rm -rf " WORK " && cp -r " BASE " " WORK);
    CHECK(db_init(WORK), "init work: %s", db_init_error());
    ok("USE d");
    ok("BEGIN");
    ok("INSERT INTO t VALUES (10001, 1, 'x')");
    ok("DELETE FROM t WHERE id <= 100");
    g_fail_fsync = 1;                                   // l'fsync del COMMIT
    CHECK(err_has("COMMIT", "COMMIT failed"), "COMMIT reports the failed fsync");
    faults_off();
    CHECK(err_has("SELECT COUNT(*) FROM t", "I/O error") && err_has("INSERT INTO t VALUES (10002, 1, 'x')", "I/O error"),
          "engine stopped after the I/O error");
    db_shutdown();
    CHECK(db_init(WORK), "restart after a failed COMMIT: %s", db_init_error());
    ok("USE d");
    check_committed("failed COMMIT not applied", 0);
    CHECK(num("SELECT COUNT(*) FROM t WHERE id = 10001") == 0, "row of the failed COMMIT absent");
    CHECK(ok("INSERT INTO t VALUES (10003, 1, 'x')") && ok("DELETE FROM t WHERE id = 10003"), "writes work again after restart");
    db_shutdown();

    // ── 2. log pieno (write non riuscita) durante una transazione ──
    sh("rm -rf " WORK " && cp -r " BASE " " WORK);
    CHECK(db_init(WORK), "init work 2");
    ok("USE d");
    ok("BEGIN");
    g_fail_write = 1;
    QueryResult* r = q("UPDATE t SET v = v + 1");
    bool failed_somewhere = !r || !r->success;
    db_result_free(r);
    r = q("COMMIT");
    failed_somewhere = failed_somewhere || !r || !r->success;
    db_result_free(r);
    faults_off();
    CHECK(failed_somewhere, "a failed log write is reported (statement or COMMIT)");
    db_shutdown();
    CHECK(db_init(WORK), "restart after a failed log write: %s", db_init_error());
    ok("USE d");
    check_committed("failed log write", 0);
    db_shutdown();

    // ── 3. arresto alla k-esima scrittura (di pagina, poi del log) durante ROLLBACK: il recupero finisce
    //       l'annullamento. Dal P1.1 il ROLLBACK lavora sulle pagine della cache: scrive solo il log ──
    int ks = 0, done_all = 0;
    for (int k = 1, by_write = 0; k < 400 && (!done_all || !by_write); k++) {
        if (done_all && !by_write) { by_write = 1; done_all = 0; k = 1; }
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        pid_t pid = fork();
        if (pid == 0) {
            if (!db_init(WORK)) _exit(2);
            ok("USE d");
            ok("BEGIN");
            ok("DELETE FROM t WHERE id <= 200");
            ok("UPDATE t SET v = v + 1000 WHERE id > 400");
            ok("INSERT INTO t VALUES (20001, 5, 'new'), (20002, 6, 'new')");
            if (by_write) g_exit_write = k; else g_exit_pwrite = k;
            db_rollback();
            ok("SELECT 1");                             // anche il buffer del log del ROLLBACK arriva nel file
            g_exit_write = g_exit_pwrite = 0;
            _exit(3);                                   // ROLLBACK finito prima della k-esima scrittura
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 3) done_all = 1;
        CHECK(db_init(WORK), "restart after a crash in ROLLBACK (k=%d): %s", k, db_init_error());
        ok("USE d");
        check_committed("crash during ROLLBACK", k);
        db_shutdown();
        ks++;
    }
    CHECK(done_all, "ROLLBACK eventually completes without a crash");
    printf("crash during ROLLBACK: %d crash points checked\n", ks);

    // ── 4. transazione aperta su disco (pagine già scritte), poi arresto alla k-esima scrittura del recupero ──
    sh("rm -rf " CRASH " && cp -r " BASE " " CRASH);
    pid_t pid = fork();
    if (pid == 0) {
        if (!db_init(CRASH)) _exit(2);
        ok("USE d");
        ok("BEGIN");
        ok("DELETE FROM t WHERE id <= 250");
        ok("UPDATE t SET v = v * 2 WHERE id > 500");
        ok("SAVEPOINT s");
        ok("ROLLBACK TO s");
        ok("CHECKPOINT");                               // pagine sul file, nel log solo i record della transazione aperta
        _exit(0);                                       // arresto con la transazione aperta
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "crash state prepared");
    ks = 0;
    done_all = 0;
    for (int k = 1; k < 400 && !done_all; k++) {
        sh("rm -rf " WORK " && cp -r " CRASH " " WORK);
        pid = fork();
        if (pid == 0) {
            g_exit_pwrite = k;
            if (!db_init(WORK)) _exit(2);
            _exit(3);                                   // recupero finito prima della k-esima scrittura
        }
        waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 3) done_all = 1;
        CHECK(db_init(WORK), "restart after a crash in recovery (k=%d): %s", k, db_init_error());
        ok("USE d");
        check_committed("crash during recovery", k);
        db_shutdown();
        ks++;
    }
    CHECK(done_all, "recovery eventually completes without a crash");
    printf("crash during recovery: %d crash points checked\n", ks);

    // ── 4b. errore di lettura del log durante il recupero: niente avvio, log e dati intatti; poi riesce ──
    sh("rm -rf " WORK " && cp -r " CRASH " " WORK);
    {
        FILE* f = fopen(WORK "/segvault.wal", "rb");
        fseek(f, 0, SEEK_END);
        long wl = ftell(f);
        fclose(f);
        g_fail_pread = 3;                                   // la terza lettura del recupero
        CHECK(!db_init(WORK) && strstr(db_init_error(), "recovery"), "recovery read error refuses to start: %s", db_init_error());
        faults_off();
        f = fopen(WORK "/segvault.wal", "rb");
        long wl2 = -1;
        if (f) { fseek(f, 0, SEEK_END); wl2 = ftell(f); fclose(f); }
        CHECK(wl2 == wl, "log kept after a failed recovery (%ld -> %ld)", wl, wl2);
        CHECK(db_init(WORK), "recovery succeeds afterwards: %s", db_init_error());
        ok("USE d");
        check_committed("recovery after a failed attempt", 0);
        db_shutdown();
    }
    // ── 4c. arresto subito dopo il recupero (prima di qualsiasi checkpoint): non si perde niente ──
    sh("rm -rf " WORK " && cp -r " CRASH " " WORK);
    pid = fork();
    if (pid == 0) { if (!db_init(WORK)) _exit(2); _exit(0); }
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "recovery in a child");
    CHECK(db_init(WORK), "restart after a crash right after recovery: %s", db_init_error());
    ok("USE d");
    check_committed("crash right after recovery", 0);
    db_shutdown();

    // ── 4d. memoria del recupero: un log di decine di MB non viene caricato in RAM ──
    {
        sh("rm -rf " WORK " && mkdir -p " WORK);
        pid = fork();
        if (pid == 0) {
            if (!db_init(WORK)) _exit(2);
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE big (id INT PRIMARY KEY, pad VARCHAR(400))");
            ok("CREATE TABLE hold (id INT PRIMARY KEY)");
            // il log cresce oltre la soglia del checkpoint (alzata: dal P1.1 una transazione aperta non lo ferma più)
            db_set_checkpoint_bytes(1LL << 30);
            DbSession* h = db_session_new();
            db_session_enter(h); ok("USE d"); ok("BEGIN"); ok("INSERT INTO hold VALUES (1)"); db_session_leave(h);
            char q[600], pad[401];
            memset(pad, 'p', 400); pad[400] = 0;
            for (int i = 0; i < 60000; i++) { snprintf(q, sizeof(q), "INSERT INTO big VALUES (%d, '%s')", i, pad); ok(q); }
            _exit(0);                                       // arresto: il log resta
        }
        waitpid(pid, &st, 0);
        struct stat ls;
        CHECK(stat(WORK "/segvault.wal", &ls) == 0 && ls.st_size > (24 << 20), "large log prepared: %lld bytes", (long long)ls.st_size);
        long rss[2] = { 0, 0 };
        for (int t = 0; t < 2; t++) {                       // 0: recupero; 1: avvio senza log (riferimento)
            int pfd[2];
            if (pipe(pfd) != 0) break;
            pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                bool good = db_init(WORK);
                struct rusage ru;
                getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
                long v = good ? (long)(ru.ru_maxrss / 1024) : -1;   // macOS: in byte (Linux: in KB)
#else
                long v = good ? ru.ru_maxrss : -1;
#endif
                if (write(pfd[1], &v, sizeof(v)) < 0) {}
                _exit(0);
            }
            close(pfd[1]);
            if (read(pfd[0], &rss[t], sizeof(rss[t])) != sizeof(rss[t])) rss[t] = -1;
            close(pfd[0]);
            waitpid(pid, &st, 0);
        }
#ifdef __SANITIZE_ADDRESS__
        // sotto ASan la memoria liberata resta in quarantena (256 MB): il confronto non vale
        CHECK(rss[0] > 0 && rss[1] > 0, "recovery of a %lld-byte log ran (memory not compared under ASan: %ld KB more)", (long long)ls.st_size, rss[0] - rss[1]);
#else
        CHECK(rss[0] > 0 && rss[1] > 0 && rss[0] - rss[1] < 16 * 1024, "recovery of a %lld-byte log uses %ld KB more than a plain start (limit 16 MB)",
              (long long)ls.st_size, rss[0] - rss[1]);
#endif
        CHECK(db_init(WORK), "reopen after the big recovery");
        ok("USE d");
        CHECK(num("SELECT COUNT(*) FROM big") == 60000 && num("SELECT COUNT(*) FROM hold") == 0, "big recovery: committed rows kept, open one undone");
        db_shutdown();
    }

    // ── 4f. P1.1: una transazione aperta non impedisce più al log di accorciarsi (checkpoint con i soli record
    //        delle transazioni aperte); dopo una caduta la transazione aperta viene annullata dai record portati ──
    for (int crash = 0; crash < 2; crash++) {
        sh("rm -rf " WORK " && mkdir -p " WORK);
        pid = fork();
        if (pid == 0) {
            if (!db_init(WORK)) _exit(2);
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE big (id INT PRIMARY KEY, pad VARCHAR(400))");
            ok("CREATE TABLE hold (id INT PRIMARY KEY, v INT)");
            ok("INSERT INTO hold VALUES (100, 1)");
            DbSession* h = db_session_new();
            db_session_enter(h); ok("USE d"); ok("BEGIN"); ok("INSERT INTO hold VALUES (1, 1)");
            ok("UPDATE hold SET v = 2 WHERE id = 100"); db_session_leave(h);
            char q[600], pad[401];
            memset(pad, 'p', 400); pad[400] = 0;
            for (int i = 0; i < 60000; i++) { snprintf(q, sizeof(q), "INSERT INTO big VALUES (%d, '%s')", i, pad); ok(q); }
            struct stat ws;
            long long wb = stat(WORK "/segvault.wal", &ws) == 0 ? (long long)ws.st_size : -1;
            if (wb < 0 || wb > (20LL << 20)) { printf("FAIL: log of %lld bytes with a transaction open\n", wb); _exit(4); }
            db_session_enter(h); ok("INSERT INTO hold VALUES (2, 1)"); db_session_leave(h);
            if (crash) _exit(0);                              // caduta: la transazione aperta va annullata
            db_session_enter(h);
            bool rb = ok("ROLLBACK");
            db_session_leave(h);
            if (!rb || num("SELECT COUNT(*) FROM hold") != 1 || num("SELECT v FROM hold WHERE id = 100") != 1) _exit(5);
            db_shutdown();
            _exit(0);
        }
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "log stays under 20 MB with a transaction open for 60 000 statements (%s): exit %d",
              crash ? "then a crash" : "then ROLLBACK", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        CHECK(db_init(WORK), "restart: %s", db_init_error());
        ok("USE d");
        CHECK(num("SELECT COUNT(*) FROM big") == 60000 && num("SELECT COUNT(*) FROM hold") == 1 &&
              num("SELECT v FROM hold WHERE id = 100") == 1, "open transaction undone from the carried records (%s): big %lld, hold %lld",
              crash ? "crash" : "rollback", num("SELECT COUNT(*) FROM big"), num("SELECT COUNT(*) FROM hold"));
        db_shutdown();
    }

    // ── 4g. P1.1: un byte cambiato nel log non viene mai applicato: a metà il recupero si ferma e lo dice; in fondo
    //        (una scrittura interrotta) il record si scarta ──
    {
        sh("rm -rf " BASE "_log && mkdir -p " BASE "_log");
        pid = fork();
        if (pid == 0) {
            if (!db_init(BASE "_log")) _exit(2);
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(40))");
            ok("CHECKPOINT");
            ok("SET GLOBAL synchronous = FULL");
            for (int i = 0; i < 40; i++) { char q[100]; snprintf(q, sizeof(q), "INSERT INTO t VALUES (%d, 'row %d')", i, i); ok(q); }
            _exit(0);                                         // il log resta con 40 inserimenti confermati
        }
        waitpid(pid, &st, 0);
        struct stat ls;
        CHECK(stat(BASE "_log/segvault.wal", &ls) == 0 && ls.st_size > 2000, "log with 40 committed inserts: %lld bytes", (long long)ls.st_size);
        long long wsz = (long long)ls.st_size;
        const long long spots[3] = { 20, wsz / 2, wsz - 30 };   // intestazione, a metà, nell'ultimo record
        for (int k = 0; k < 3; k++) {
            sh("rm -rf " WORK " && cp -r " BASE "_log " WORK);
            FILE* f = fopen(WORK "/segvault.wal", "r+b");
            fseek(f, spots[k], SEEK_SET);
            int ch = fgetc(f);
            fseek(f, spots[k], SEEK_SET);
            fputc(ch ^ 0x40, f);
            fclose(f);
            bool up = db_init(WORK);
            if (k < 2) {
                CHECK(!up && strstr(db_init_error(), "damaged"), "flipped byte at %lld of the log refused: %s", spots[k], db_init_error());
                struct stat l2;
                CHECK(stat(WORK "/segvault.wal", &l2) == 0 && l2.st_size == wsz, "damaged log left unchanged");
            } else {
                CHECK(up, "damaged last record dropped as an interrupted write: %s", db_init_error());
                if (up) {
                    ok("USE d");
                    long long n = num("SELECT COUNT(*) FROM t");
                    CHECK(n == 39 && num("SELECT COUNT(*) FROM t WHERE v <> CONCAT('row ', id)") == 0,
                          "only the damaged last insert lost, nothing wrong applied: %lld rows", n);
                    db_shutdown();
                }
            }
        }
        sh("rm -rf " BASE "_log");
    }

    // ── 4h. P1.1: file dei dati della 1.3.0 (formato 1) convertito al formato 2 all'apertura: stessi dati, righe
    //        grandi riscritte, pagine piene sistemate; una conversione interrotta riparte dalla copia .v1 ──
    {
        for (int interrupted = 0; interrupted < 2; interrupted++) {
            sh_fixture();
            if (interrupted) {                                  // copia fatta, file dei dati rovinato a metà conversione
                sh("cp " WORK "/segvault.db " WORK "/segvault.db.v1 && dd if=/dev/zero of=" WORK "/segvault.db bs=4096 seek=20 count=30 conv=notrunc 2>/dev/null");
            }
            CHECK(db_init(WORK), "format 1 file opened (%s): %s", interrupted ? "interrupted upgrade" : "first open", db_init_error());
            ok("USE m");
            CHECK(num("SELECT COUNT(*) FROM small") == 2572 && num("SELECT SUM(LENGTH(v)) FROM small") == 90942 &&
                  num("SELECT SUM(id) FROM small") == 3858858, "small rows unchanged after the upgrade: %lld", num("SELECT COUNT(*) FROM small"));
            CHECK(num("SELECT SUM(LENGTH(data)) FROM big") == 300000 && num("SELECT COUNT(*) FROM big WHERE data = REPEAT(SUBSTR(data, 1, 1), LENGTH(data))") == 5,
                  "large rows (overflow chains rewritten) intact");
            CHECK(num("SELECT SUM(LENGTH(pad)) FROM full1") == 39921, "rows of full pages intact");
            CHECK(ok("INSERT INTO small VALUES (99999, 'after upgrade')") && num("SELECT COUNT(*) FROM small") == 2573, "writes after the upgrade");
            db_shutdown();
            CHECK(access(WORK "/segvault.db.v1", F_OK) != 0, "the format 1 copy is removed after the upgrade");
            CHECK(db_init(WORK), "reopen in format 2");
            ok("USE m");
            CHECK(num("SELECT COUNT(*) FROM small") == 2573, "data kept across the restart");
            db_shutdown();
        }
        // un byte cambiato in una pagina del file dei dati: la pagina è rifiutata (CRC), mai letta come buona
        sh_fixture();
        CHECK(db_init(WORK), "open for the page corruption test");
        db_shutdown();
        FILE* f = fopen(WORK "/segvault.db", "r+b");
        fseek(f, 5 * 4096 + 1000, SEEK_SET);
        int ch = fgetc(f);
        fseek(f, 5 * 4096 + 1000, SEEK_SET);
        fputc(ch ^ 0x20, f);
        fclose(f);
        CHECK(db_init(WORK), "open with a damaged page");
        ok("USE m");
        QueryResult* qr = q("SELECT COUNT(*) FROM small");
        CHECK(qr && !qr->success && strstr(qr->error, "damaged"), "flipped byte in a data page reported: %s", qr ? (qr->success ? "no error" : qr->error) : "null");
        db_result_free(qr);
        db_shutdown();
    }

    // ── 4i. P1.1: pagina scritta a metà (scrittura interrotta, "torn page"): il recupero la rimette dall'immagine
    //        scritta nel log prima della pagina (doppia scrittura) ──
    for (int tpass = 0; tpass < 2; tpass++) {
        sh("rm -rf " WORK " && mkdir -p " WORK);
        pid = fork();
        if (pid == 0) {
            db_set_cache_size(4);                               // cache piccola: le pagine sporche escono durante il carico
            db_set_checkpoint_bytes(1LL << 30);                 // nessun checkpoint automatico: le scritture restano "in volo"
            if (!db_init(WORK)) _exit(2);
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE tp (id INT PRIMARY KEY, pad VARCHAR(200))");
            char q2[400], pad[201];
            memset(pad, 'q', 200); pad[200] = 0;
            ok("BEGIN");
            for (int i = 0; i < 30000; i++) { snprintf(q2, sizeof(q2), "INSERT INTO tp VALUES (%d, '%s')", i, pad); ok(q2); }
            ok("COMMIT");
            if (tpass == 1) {                                   // pagine vecchie (prima del checkpoint): scritte con l'immagine
                ok("CHECKPOINT");
                ok("UPDATE tp SET pad = REPEAT('r', 200)");
            }
            _exit(0);                                           // pagine nuove: rifatte da vuote dal log; vecchie: dall'immagine
        }
        waitpid(pid, &st, 0);
        struct stat ds;
        CHECK(stat(WORK "/segvault.db", &ds) == 0 && ds.st_size > 200 * 4096, "pages written during the load: %lld bytes", (long long)ds.st_size);
        int torn = 0;
        for (long pg = 20; pg < 200; pg += 37) {                // metà pagina azzerata: come una scrittura interrotta
            FILE* f = fopen(WORK "/segvault.db", "r+b");
            char z[2048];
            memset(z, 0, sizeof(z));
            fseek(f, pg * 4096 + 2048, SEEK_SET);
            if (fwrite(z, 1, sizeof(z), f) == sizeof(z)) torn++;
            fclose(f);
        }
        CHECK(db_init(WORK), "recovery with %d torn pages: %s", torn, db_init_error());
        ok("USE d");
        CHECK(num("SELECT COUNT(*) FROM tp") == 30000 && num("SELECT COUNT(*) FROM tp WHERE LENGTH(pad) = 200") == 30000 &&
              num("SELECT SUM(id) FROM tp") == 449985000LL && num("SELECT COUNT(*) FROM tp WHERE pad LIKE 'r%'") == (tpass ? 30000 : 0),
              "torn pages repaired (%s): %lld rows", tpass ? "old pages, from their images" : "new pages, from the log",
              num("SELECT COUNT(*) FROM tp"));
        db_shutdown();
    }

    // ── 4e. SET synchronous (P1.4): quanti fsync per 20 INSERT in autocommit e un COMMIT ──
    {
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        CHECK(db_init(WORK), "init work 4e");
        ok("USE d");
        ok("CREATE TABLE s (id INT PRIMARY KEY)");
        long counts[3];
        const char* modes[3] = { "OFF", "NORMAL", "FULL" };
        for (int m = 0; m < 3; m++) {
            char q[120];
            snprintf(q, sizeof(q), "SET GLOBAL synchronous = %s", modes[m]);
            CHECK(ok(q), "set synchronous %s", modes[m]);
            usleep(150000);                                     // NORMAL: fuori dalla finestra di 100 ms
            long before = g_fsyncs;
            for (int i = 0; i < 20; i++) { snprintf(q, sizeof(q), "INSERT INTO s VALUES (%d)", m * 100 + i); ok(q); }
            ok("BEGIN"); snprintf(q, sizeof(q), "INSERT INTO s VALUES (%d)", m * 100 + 50); ok(q); ok("COMMIT");
            counts[m] = g_fsyncs - before;
        }
        CHECK(counts[0] == 0, "synchronous = OFF: no fsync (%ld)", counts[0]);
        CHECK(counts[1] >= 1 && counts[1] <= 4, "synchronous = NORMAL: grouped (%ld fsyncs for 21 commits)", counts[1]);
        CHECK(counts[2] >= 21, "synchronous = FULL: one fsync per commit (%ld)", counts[2]);
        QueryResult* sr = q("SELECT @@synchronous");
        CHECK(sr && sr->success && !strcmp(sr->rows[0].cells[0].value, "FULL"), "@@synchronous");
        db_result_free(sr);
        CHECK(!ok("SET synchronous = SOMETIMES"), "bad synchronous value refused");
        // P1.10: cache delle pagine ridimensionata a caldo, i dati restano giusti
        CHECK(num("SELECT @@cache_size") >= 4, "automatic cache size: %lld MB", num("SELECT @@cache_size"));
        CHECK(ok("SET GLOBAL cache_size = 1") && num("SELECT @@cache_size") == 1, "cache_size = 1 MB");
        check_committed("after shrinking the cache", 0);
        CHECK(ok("SET GLOBAL cache_size = 64") && num("SELECT @@cache_size") == 64, "cache_size = 64 MB");
        check_committed("after growing the cache", 0);
        CHECK(!ok("SET GLOBAL cache_size = 0"), "cache_size 0 refused");
        ok("SET synchronous = NORMAL");
        ok("INSERT INTO s VALUES (999)");
        long before = g_fsyncs;
        usleep(150000);
        db_sync_tick();
        CHECK(g_fsyncs == before + 1, "NORMAL: the tick syncs the last autocommit write");
        db_shutdown();
    }

    // ── 4f. ROLLBACK O(transazione) (P1.2): gli indici delle altre tabelle restano, quelli toccati sono giusti ──
    {
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        CHECK(db_init(WORK), "init work 4f");
        ok("USE d");
        ok("CREATE TABLE small (id INT PRIMARY KEY, v INT)");
        ok("INSERT INTO small VALUES (1, 10), (2, 20), (3, 30)");
        CHECK(num("SELECT v FROM t WHERE id = 77") == 77 && num("SELECT v FROM small WHERE id = 2") == 20, "indexes built");
        QueryResult* st0 = q("SHOW STATUS");
        int mi0 = -1;
        for (int i = 0; st0 && st0->success && i < st0->num_rows; i++)
            if (!strcmp(st0->rows[i].cells[0].value, "in_memory_indexes")) mi0 = atoi(st0->rows[i].cells[1].value);
        db_result_free(st0);
        double t0 = 0;
        {
            struct timespec a; clock_gettime(CLOCK_MONOTONIC, &a); t0 = a.tv_sec * 1e3 + a.tv_nsec / 1e6;
        }
        for (int k = 0; k < 200; k++) {
            ok("BEGIN");
            char q2[120];
            snprintf(q2, sizeof(q2), "INSERT INTO small VALUES (%d, 1)", 1000 + k);
            ok(q2);
            ok("DELETE FROM small WHERE id = 1");
            ok("ROLLBACK");
        }
        struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b);
        printf("200 x (BEGIN; INSERT; DELETE; ROLLBACK): %.1f ms\n", b.tv_sec * 1e3 + b.tv_nsec / 1e6 - t0);
        QueryResult* st1 = q("SHOW STATUS");
        int mi1 = -1;
        for (int i = 0; st1 && st1->success && i < st1->num_rows; i++)
            if (!strcmp(st1->rows[i].cells[0].value, "in_memory_indexes")) mi1 = atoi(st1->rows[i].cells[1].value);
        db_result_free(st1);
        // (t ha il suo albero su disco dalla chiusura di BASE, P1.6: in memoria c'è solo l'indice di small)
        bool t_tree = false;
        QueryResult* ex = q("EXPLAIN SELECT v FROM t WHERE id = 77");
        for (int i = 0; ex && ex->success && i < ex->num_rows; i++)
            for (int j = 0; j < ex->num_cols; j++) if (!ex->rows[i].cells[j].is_null && strstr(ex->rows[i].cells[j].value, "B+tree on disk")) t_tree = true;
        db_result_free(ex);
        CHECK(mi0 >= 1 && mi1 >= mi0 - 1 && t_tree, "the index of the untouched table survives the rollbacks (%d -> %d, on-disk tree %d)", mi0, mi1, t_tree);
        CHECK(num("SELECT v FROM small WHERE id = 1") == 10 && num("SELECT COUNT(*) FROM small") == 3 &&
              num("SELECT COUNT(*) FROM small WHERE id = 1050") == 0 && num("SELECT v FROM t WHERE id = 77") == 77,
              "rows and indexes right after the rollbacks");
        // ROLLBACK TO su una tabella, poi COMMIT
        ok("BEGIN"); ok("INSERT INTO small VALUES (4, 40)"); ok("SAVEPOINT a"); ok("DELETE FROM small WHERE id = 2");
        ok("ROLLBACK TO a"); ok("COMMIT");
        CHECK(num("SELECT v FROM small WHERE id = 2") == 20 && num("SELECT v FROM small WHERE id = 4") == 40, "ROLLBACK TO keeps indexes right");
        // DDL nella transazione: ROLLBACK invalida tutto e resta corretto
        // (un DDL fa commit implicito come in MySQL: la transazione resta segnata da una CALL, che non lo fa)
        ok("CREATE PROCEDURE durp() SELECT 1");
        ok("BEGIN"); ok("CALL durp()"); ok("INSERT INTO small VALUES (5, 50)"); ok("ROLLBACK");
        CHECK(num("SELECT COUNT(*) FROM small WHERE id = 5") == 0, "rollback with DDL");
        ok("DROP PROCEDURE durp");
        check_committed("rollback scope", 0);
        db_shutdown();
    }

    // ── 4g. versione confermata con 100 000 righe modificate in sospeso (P1.8): lineare, non quadratica ──
    {
        sh("rm -rf " WORK " && mkdir -p " WORK);
        CHECK(db_init(WORK), "init work 4g");
        ok("CREATE DATABASE d"); ok("USE d");
        ok("CREATE TABLE m (id INT PRIMARY KEY, v INT)");
        ok("INSERT INTO m VALUES (1, 1), (2, 2)");
        DbSession* w = db_session_new();
        db_session_enter(w);
        ok("USE d");
        ok("BEGIN");
        char* big = malloc(1 << 20);
        for (int i = 0; i < 100000; ) {
            size_t len = (size_t)sprintf(big, "INSERT INTO m VALUES ");
            for (int k = 0; k < 1000 && i < 100000; k++, i++) len += (size_t)sprintf(big + len, "%s(%d, %d)", k ? "," : "", 10 + i, i);
            ok(big);
        }
        ok("UPDATE m SET v = v + 1 WHERE id < 50000");
        free(big);
        db_session_leave(w);
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        long long c = num("SELECT COUNT(*) FROM m");            // altra sessione: la versione confermata
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
        printf("committed-version read with 150 000 pending changes: %.1f ms\n", ms);
        CHECK(c == 2 && ms < 2000, "committed version with 150 000 pending changes: %lld rows in %.1f ms", c, ms);
        db_session_enter(w); CHECK(ok("ROLLBACK"), "rollback of the big transaction"); db_session_leave(w);
        CHECK(num("SELECT COUNT(*) FROM m") == 2, "big transaction rolled back: %lld", num("SELECT COUNT(*) FROM m"));
        db_session_end(w);
        db_shutdown();
    }

    // ── 5. arresto con una transazione aperta in un'altra sessione: il log resta, le sue righe spariscono ──
    sh("rm -rf " WORK " && cp -r " BASE " " WORK);
    CHECK(db_init(WORK), "init work 5");
    DbSession* a = db_session_new();
    CHECK(a && db_session_enter(a), "session A");
    ok("USE d");
    ok("BEGIN");
    ok("DELETE FROM t WHERE id <= 50");
    ok("INSERT INTO t VALUES (30001, 1, 'a')");
    db_session_leave(a);                                // A resta con la transazione aperta
    db_shutdown();
    CHECK(access(WORK "/segvault.wal", F_OK) == 0, "log kept when a session still has an open transaction");
    CHECK(db_init(WORK), "restart: %s", db_init_error());
    ok("USE d");
    check_committed("open transaction of another session at shutdown", 0);
    CHECK(num("SELECT COUNT(*) FROM t WHERE id = 30001") == 0, "uncommitted row of session A gone");
    db_shutdown();
    free(a);                                            // (la sessione del motore di prima del riavvio)

    // ── 6. pagina danneggiata: lo statement fallisce, mai un risultato con meno righe (P0.10) ──
    for (int variant = 0; variant < 3; variant++) {
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        FILE* f = fopen(WORK "/segvault.db", "r+b");
        CHECK(f != NULL, "open data file");
        if (f) {
            long page = 6 + variant;
            unsigned char bad[2] = { 0xF0, 0xFF };
            // 0: num_slots enorme; 1: offset di uno slot fuori dalla pagina; 2: page_id sbagliato
            long off = variant == 0 ? page * 4096 + 6 : variant == 1 ? page * 4096 + 12 : page * 4096;
            fseek(f, off, SEEK_SET);
            fwrite(bad, 1, 2, f);
            fclose(f);
        }
        CHECK(db_init(WORK), "init with a damaged page: %s", db_init_error());
        ok("USE d");
        QueryResult* dr = q("SELECT COUNT(*) FROM t");
        CHECK(dr && !dr->success && strstr(dr->error, "damaged"), "COUNT(*) over a damaged page fails (variant %d): %s", variant,
              dr ? (dr->success ? dr->rows[0].cells[0].value : dr->error) : "null");
        db_result_free(dr);
        CHECK(err_has("UPDATE t SET v = v + 1", "damaged") && err_has("DELETE FROM t WHERE v > 0", "damaged"),
              "UPDATE / DELETE over a damaged page fail (variant %d)", variant);
        db_shutdown();
    }

    // ── 7. catalogo e utenti danneggiati: il motore non parte e i file restano com'è (P0.7) ──
    {
        FILE* f = fopen(BASE "/segvault.cat", "rb");
        static unsigned char cat[1 << 22];
        size_t clen = f ? fread(cat, 1, sizeof(cat), f) : 0;
        if (f) fclose(f);
        CHECK(clen > 100, "catalog read");
        for (int t = 0; t < 10 && clen > 100; t++) {
            size_t cut = 1 + (size_t)((unsigned long long)(t + 1) * 2654435761ull % (clen - 20));   // mai la sola coda
            sh("rm -rf " WORK " && cp -r " BASE " " WORK);
            f = fopen(WORK "/segvault.cat", "wb");
            fwrite(cat, 1, cut, f);
            fclose(f);
            CHECK(!db_init(WORK) && strstr(db_init_error(), "catalog"), "truncated catalog (%zu of %zu bytes) refused: %s", cut, clen, db_init_error());
            f = fopen(WORK "/segvault.cat", "rb");
            static unsigned char back[1 << 22];
            size_t bl = f ? fread(back, 1, sizeof(back), f) : 0;
            if (f) fclose(f);
            CHECK(bl == cut && !memcmp(back, cat, cut), "truncated catalog left unchanged");
        }
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        f = fopen(WORK "/segvault.cat", "r+b");
        unsigned v = 99, v_orig = 0;
        fseek(f, 8, SEEK_SET);
        if (fread(&v_orig, 4, 1, f) != 1) v_orig = 0;
        fseek(f, 8, SEEK_SET);
        fwrite(&v, 4, 1, f);
        fclose(f);
        CHECK(!db_init(WORK) && strstr(db_init_error(), "newer"), "catalog of a newer version refused: %s", db_init_error());
        f = fopen(WORK "/segvault.cat", "r+b");                       // un byte cambiato: il CRC lo vede
        fseek(f, 300, SEEK_SET);
        int ch = fgetc(f);
        fseek(f, 300, SEEK_SET);
        fputc(ch ^ 0x55, f);
        v = v_orig;
        fseek(f, 8, SEEK_SET);
        fwrite(&v, 4, 1, f);
        fclose(f);
        CHECK(!db_init(WORK) && strstr(db_init_error(), "checksum"), "flipped byte in the catalog detected: %s", db_init_error());
        // salvataggio interrotto prima della sostituzione: resta solo il temporaneo, che si usa
        sh("rm -rf " WORK " && cp -r " BASE " " WORK " && mv " WORK "/segvault.cat " WORK "/segvault.cat.tmp");
        CHECK(db_init(WORK), "catalog recovered from segvault.cat.tmp: %s", db_init_error());
        ok("USE d");
        check_committed("catalog from the temporary file", 0);
        CHECK(ok("CREATE USER zoe IDENTIFIED BY 'zoe-pass'") && ok("CREATE USER yan IDENTIFIED BY 'yan-pass'"), "users created");
        db_shutdown();
        CHECK(access(WORK "/segvault.cat", F_OK) == 0 && access(WORK "/segvault.cat.tmp", F_OK) != 0, "temporary catalog renamed");
        // users.dat troncato (l'ultimo utente perso): rifiutato, mai "nessun utente" = tutti root
        sh("grep -v '^user yan\\|^grant yan' " WORK "/users.dat > " WORK "/u && mv " WORK "/u " WORK "/users.dat");
        CHECK(!db_init(WORK) && strstr(db_init_error(), "users"), "truncated users file refused: %s", db_init_error());
    }

    // ── 7b. caduta di corrente alla k-esima scrittura (P3.1): resta su disco solo ciò che un fsync aveva
    //        confermato; dopo il recupero ci sono tutte le transazioni confermate e nessuna delle altre ──
    {
        int points = 0, pw_done = 0;
        for (int k = 1; k < 2000 && !pw_done; k += (k < 60 ? 1 : 7)) {
            sh("rm -rf " WORK " && cp -r " BASE " " WORK);
            remove(POWER_JOURNAL);
            pid_t pp = fork();
            if (pp == 0) {
                if (!db_init(WORK)) _exit(2);
                ok("USE d");
                ok("SET GLOBAL synchronous = FULL");
                g_power = true;
                g_power_at = k;
                // ogni COMMIT riuscito scrive il suo numero in un file fuori dal motore (sopravvive alla corrente)
                for (int t2 = 0; t2 < 12; t2++) {
                    char q2[200];
                    ok("BEGIN");
                    snprintf(q2, sizeof(q2), "INSERT INTO t VALUES (%d, 0, 'p')", 50000 + t2);
                    ok(q2);
                    snprintf(q2, sizeof(q2), "DELETE FROM t WHERE id = %d", 1 + t2);
                    ok(q2);
                    snprintf(q2, sizeof(q2), "UPDATE t SET v = v + 1000000 WHERE id = %d", 100 + t2);
                    ok(q2);
                    if (ok("COMMIT")) {
                        FILE* cf = fopen("sv_dur_commits", "a");
                        if (cf) { fprintf(cf, "%d\n", t2); fclose(cf); }
                    }
                }
                g_power = false;
                _exit(3);
            }
            remove("sv_dur_commits");
            int ps;
            waitpid(pp, &ps, 0);
            if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) pw_done = 1;
            power_restore();
            int committed = 0;
            FILE* cf = fopen("sv_dur_commits", "r");
            int x;
            while (cf && fscanf(cf, "%d", &x) == 1) committed = x + 1;
            if (cf) fclose(cf);
            remove("sv_dur_commits");
            CHECK(db_init(WORK), "restart after a power cut at write %d: %s", k, db_init_error());
            ok("USE d");
            // transazioni confermate: le prime committed; quella in corso (se c'è) per intero o per niente
            long long c_new = num("SELECT COUNT(*) FROM t WHERE id >= 50000");
            long long c_all = num("SELECT COUNT(*) FROM t"), c_dist = num("SELECT COUNT(DISTINCT id) FROM t");
            long long upd = num("SELECT COUNT(*) FROM t WHERE v >= 1000000");
            bool whole = (c_new == committed || c_new == committed + 1) && upd == c_new && c_all == N && c_dist == N;
            CHECK(whole, "power cut at write %d: %d commits reported, %lld new rows, %lld updated, %lld rows (%lld distinct)",
                  k, committed, c_new, upd, c_all, c_dist);
            db_shutdown();
            points++;
        }
        CHECK(pw_done, "the workload eventually completes before the power cut");
        printf("power cut: %d points checked\n", points);
    }

    // ── 7c. P1.1: caduta di corrente a OGNI scrittura di un carico di 10 transazioni interlacciate su 3 sessioni
    //        (ognuna sulla sua tabella: i lock sono per tabella). Dopo il recupero: ogni transazione confermata
    //        c'è per intero, quella del COMMIT in corso per intero o per niente, le altre per niente ──
    {
        sh("rm -rf " BASE "_il && mkdir -p " BASE "_il");
        if (db_init(BASE "_il")) {
            ok("CREATE DATABASE d"); ok("USE d");
            for (int k = 0; k < 3; k++) {
                char q[200];
                snprintf(q, sizeof(q), "CREATE TABLE s%d (id INT PRIMARY KEY, v INT, pad VARCHAR(100))", k);
                ok(q);
                for (int i = 0; i < 40; i++) { snprintf(q, sizeof(q), "INSERT INTO s%d VALUES (%d, %d, 'base')", k, i, i); ok(q); }
            }
            db_shutdown();
        }
        int points = 0, il_done = 0, bad = 0;
        for (int k = 1; k < 4000 && !il_done; k++) {
            sh("rm -rf " WORK " && cp -r " BASE "_il " WORK);
            remove(POWER_JOURNAL);
            remove("sv_dur_commits");
            pid_t pp = fork();
            if (pp == 0) {
                if (!db_init(WORK)) _exit(2);
                ok("USE d");
                ok("SET GLOBAL synchronous = FULL");
                DbSession* ses[3];
                for (int j = 0; j < 3; j++) { ses[j] = db_session_new(); db_session_enter(ses[j]); ok("USE d"); db_session_leave(ses[j]); }
                g_power = true;
                g_power_at = k;
                int cur[3] = { -1, -1, -1 }, step[3] = { 0, 0, 0 }, next_tx = 0, done = 0;
                for (int tick = 0; done < 10 && tick < 1000; tick++) {
                    int j = tick % 3;
                    if (cur[j] < 0) { if (next_tx >= 10) continue; cur[j] = next_tx++; step[j] = 0; }
                    int t = cur[j];
                    char q[200];
                    db_session_enter(ses[j]);
                    switch (step[j]) {
                        case 0: ok("BEGIN"); break;
                        case 1: snprintf(q, sizeof(q), "INSERT INTO s%d VALUES (%d, 0, 'tx')", j, 1000 + t); ok(q); break;
                        case 2: snprintf(q, sizeof(q), "UPDATE s%d SET v = v + 1000000 WHERE id = %d", j, t); ok(q); break;
                        case 3: snprintf(q, sizeof(q), "DELETE FROM s%d WHERE id = %d", j, 20 + t); ok(q); break;
                        case 4:
                            if (ok("COMMIT")) {
                                FILE* cf = fopen("sv_dur_commits", "a");
                                if (cf) { fprintf(cf, "%d\n", t); fclose(cf); }
                            }
                            break;
                    }
                    db_session_leave(ses[j]);
                    if (++step[j] == 5) { cur[j] = -1; done++; }
                }
                g_power = false;
                _exit(3);
            }
            int ps;
            waitpid(pp, &ps, 0);
            if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) il_done = 1;
            power_restore();
            bool reported[10] = { false };
            int nrep = 0, x;
            FILE* cf = fopen("sv_dur_commits", "r");
            while (cf && fscanf(cf, "%d", &x) == 1) if (x >= 0 && x < 10) { reported[x] = true; nrep++; }
            if (cf) fclose(cf);
            if (!db_init(WORK)) { bad++; CHECK(false, "interleaved: restart after a power cut at write %d: %s", k, db_init_error()); continue; }
            ok("USE d");
            int extra = 0;
            bool whole = true;
            for (int t = 0; t < 10; t++) {
                int j = t % 3;                                  // la sessione che l'ha eseguita (assegnazione a turno)
                (void)j;
                long long ins = 0, upd = 0, del = 0;
                for (int jj = 0; jj < 3; jj++) {
                    char q[200];
                    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM s%d WHERE id = %d", jj, 1000 + t); ins += num(q);
                }
                // UPDATE e DELETE della transazione t sono sulla stessa tabella del suo INSERT
                int tab = -1;
                for (int jj = 0; jj < 3 && tab < 0; jj++) { char q[200]; snprintf(q, sizeof(q), "SELECT COUNT(*) FROM s%d WHERE id = %d", jj, 1000 + t); if (num(q)) tab = jj; }
                if (tab >= 0) {
                    char q[200];
                    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM s%d WHERE id = %d AND v >= 1000000", tab, t); upd = num(q);
                    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM s%d WHERE id = %d", tab, 20 + t); del = 1 - num(q);
                }
                bool present = ins == 1;
                if (present && (upd != 1 || del != 1)) whole = false;          // parziale: mai
                if (ins > 1) whole = false;
                if (reported[t] && !present) whole = false;                    // confermata ma persa
                if (present && !reported[t]) extra++;                          // il COMMIT in corso
            }
            long long total = 0;
            for (int jj = 0; jj < 3; jj++) { char q[100]; snprintf(q, sizeof(q), "SELECT COUNT(*) FROM s%d WHERE v >= 1000000", jj); total += num(q); }
            if (!whole || extra > 1) bad++;
            CHECK(whole && extra <= 1, "interleaved power cut at write %d: %d commits reported, %d unreported present, %lld updates",
                  k, nrep, extra, total);
            db_shutdown();
            points++;
        }
        CHECK(il_done, "the interleaved workload eventually completes before the power cut");
        printf("interleaved power cut (10 transactions, 3 sessions): every one of %d writes checked, %d bad\n", points, bad);
        sh("rm -rf " BASE "_il");
    }

    // ── 7d. PD5: caduta di corrente con scritture riordinate e strappate, FULL e NORMAL (vedi reorder_round) ──
    {
        reorder_base();
        const char* env = getenv("SV_DUR_SEEDS");             // più giri per le prove lunghe (fuzz/settimanale)
        int seeds = env && atoi(env) > 0 ? atoi(env) : 3;
        int rounds = 0, bad = 0;
        long writes = 0;
        for (int m = 0; m < 2; m++) {
            bool finished = false;
            for (long k = 1; k < 100000 && !finished; k++)
                for (int sd = 0; sd <= seeds && !finished; sd++) {
                    char why[300];
                    int rr = reorder_round(k, sd ? (unsigned)(k * 7919 + sd) : 0, m == 0, why, sizeof(why));
                    if (rr == 2) { finished = true; if (k - 1 > writes) writes = k - 1; break; }
                    rounds++;
                    if (rr) bad++;
                    CHECK(rr == 0, "%s power cut at write %ld, seed %d: %s", m == 0 ? "FULL" : "NORMAL", k, sd, why);
                }
            CHECK(finished, "the reordered workload completes before the power cut");
        }
        printf("reordered/torn power cut (%d transactions, 3 sessions, FULL and NORMAL, %d seeds): %d rounds over %ld writes, %d bad\n",
               RO_TX, seeds, rounds, writes, bad);
        sh("rm -rf " RO_BASE);
    }

    // ── 7b. memoria esaurita (P3.8): l'N-esima allocazione fallisce, per ogni N del carico (avvio compreso).
    //        Regola: arresto controllato (SIGABRT con "out of memory") o errore dell'istruzione, mai un crash
    //        diverso; al riavvio le righe confermate ci sono tutte, quelle della transazione aperta nessuna;
    //        un'istruzione fallita con un errore lascia la transazione aperta (come MySQL), quindi il COMMIT
    //        può confermare meno di 30 righe, ma ogni UPDATE è intero. ──
    {
        #define OOM_WORK() do { \
            if (!db_init(WORK)) _exit(2); \
            q("SET synchronous = FULL"); q("USE d"); \
            q("BEGIN"); \
            for (int i_ = 0; i_ < 30; i_++) { char s_[200]; snprintf(s_, sizeof(s_), "INSERT INTO t VALUES (%d, 1, 'oom')", 100000 + i_); q(s_); } \
            q("UPDATE t SET pad = 'x' WHERE id >= 100000"); \
            q("COMMIT"); \
            q("BEGIN"); q("DELETE FROM t WHERE id <= 300"); q("SELECT COUNT(*), SUM(v) FROM t"); \
        } while (0)
        sh("rm -rf " WORK " && cp -r " BASE " " WORK);
        pid_t cp = fork();
        if (cp == 0) {                                   // passata di conteggio: quante allocazioni fa il carico
            g_allocs = 0;
            OOM_WORK();
            FILE* f = fopen(WORK "_allocs", "w");
            if (f) { fprintf(f, "%ld\n", g_allocs); fclose(f); }
            _exit(3);
        }
        int cst = 0;
        waitpid(cp, &cst, 0);
        long total = 0;
        FILE* f = fopen(WORK "_allocs", "r");
        if (f) { if (fscanf(f, "%ld", &total) != 1) total = 0; fclose(f); }
        remove(WORK "_allocs");
        CHECK(WIFEXITED(cst) && WEXITSTATUS(cst) == 3 && total > 100, "allocation count of the workload: %ld", total);
        long stride = total > 400 ? total / 400 : 1;   // SV_OOM_ALL=1: ogni allocazione
        if (getenv("SV_OOM_ALL")) stride = 1;
        int points = 0, aborted = 0, bad = 0;
        for (long k = 1; k <= total + 1; k += stride) {
            sh("rm -rf " WORK " && cp -r " BASE " " WORK);
            pid_t pid2 = fork();
            if (pid2 == 0) {
                struct rlimit nocore = { 0, 0 };
                setrlimit(RLIMIT_CORE, &nocore);
#ifdef __linux__
                prctl(PR_SET_DUMPABLE, 0);   // con core_pattern a pipe RLIMIT_CORE non basta: ogni SIGABRT avviava systemd-coredump (~40 ms)
#endif
                if (!getenv("SV_OOM_STDERR") && !freopen("/dev/null", "w", stderr)) {}   // (SV_OOM_STDERR=1: rapporti di ASan)
                if (getenv("SV_OOM_STDERR")) fprintf(stderr, "[oom point %ld]\n", k);
                g_fail_alloc = k;
                OOM_WORK();
                _exit(3);
            }
            int st2 = 0;
            waitpid(pid2, &st2, 0);
            bool clean = (WIFEXITED(st2) && (WEXITSTATUS(st2) == 3 || WEXITSTATUS(st2) == 2)) ||
                         (WIFSIGNALED(st2) && WTERMSIG(st2) == SIGABRT);
            if (WIFSIGNALED(st2) && WTERMSIG(st2) == SIGABRT) aborted++;
            if (!clean) { bad++; CHECK(0, "allocation failure %ld: child ended with status %d", k, st2); continue; }
            if (!db_init(WORK)) { bad++; CHECK(0, "restart after allocation failure %ld: %s", k, db_init_error()); continue; }
            ok("USE d");
            long long c = num("SELECT COUNT(*) FROM t WHERE id <= 600"), sum = num("SELECT SUM(v) FROM t WHERE id <= 600");
            long long extra = num("SELECT COUNT(*) FROM t WHERE id >= 100000");
            long long padx = num("SELECT COUNT(*) FROM t WHERE id >= 100000 AND pad = 'x'");
            if (!(c == N && sum == (long long)N * (N + 1) / 2 && extra >= 0 && extra <= 30 && (padx == 0 || padx == extra))) {
                bad++;
                CHECK(0, "after allocation failure %ld: count %lld, sum %lld, new rows %lld (updated %lld)", k, c, sum, extra, padx);
            }
            db_shutdown();
            points++;
        }
        g_fail_alloc = 0;
        CHECK(bad == 0, "allocation-failure sweep: %d bad outcomes", bad);
        CHECK(aborted > 0, "some allocation failures stop the process with the out-of-memory handler");
        printf("allocation failures: %d points checked (%d stopped by the out-of-memory handler)\n", points, aborted);
        #undef OOM_WORK
    }

    // ── 8. file oltre 2 GiB: pagina 600 000 (offset 2,4 GB) scritta e riletta (P0.12) ──
    {
        int fd = open(WORK "_big", O_RDWR | O_CREAT | O_TRUNC, 0600);
        Page* pg = page_create(600000);
        CHECK(fd >= 0 && pg && page_insert(pg, "big-file-row", 12) == 0, "sparse page prepared");
        CHECK(pg && page_write(pg, fd) == SV_OK, "write page 600000");
        Page* back = page_read(600000, fd);
        uint16_t bl = 0;
        const void* row = back ? page_get_slot(back, 0, &bl) : NULL;
        CHECK(back && back->page_id == 600000 && row && bl == 12 && !memcmp(row, "big-file-row", 12), "read page 600000 back");
        CHECK(lseek(fd, 0, SEEK_END) == (off_t)600001 * 4096, "file size past 2 GiB");
        page_free(pg);
        page_free(back);
        if (fd >= 0) close(fd);
        unlink(WORK "_big");
    }

    // ── 9. P1.11: il DDL va nel log (record LOG_CATALOG), non più catalogo intero + fsync. Caduta di corrente a
    //       ogni scrittura di un carico di DDL e DML: dopo il recupero lo schema è quello dopo gli statement
    //       confermati (quello in corso per intero o per niente) ──
    {
        static const char* steps[] = {
            "CREATE TABLE a (id INT PRIMARY KEY, v INT)",
            "INSERT INTO a VALUES (1, 1), (2, 2)",
            "ALTER TABLE a ADD COLUMN w VARCHAR(20) DEFAULT 'x'",
            "CREATE INDEX ia ON a (v)",
            "CREATE VIEW va AS SELECT id FROM a",
            "CREATE TABLE b (id INT)",
            "INSERT INTO b VALUES (7)",
            "RENAME TABLE b TO c",
            "CREATE DATABASE e2",
            "CREATE TABLE e2.x (id INT)",
            "DROP TABLE c",
            "DROP DATABASE e2",
            "TRUNCATE TABLE a",
            "INSERT INTO a (id, v) VALUES (5, 5)",
        };
        enum { NSTEP = (int)(sizeof(steps) / sizeof(steps[0])) };
        // stato atteso dopo i primi p statement: righe di a (-1 = non c'è), colonna w, indice ia, vista va,
        // righe di b, righe di c, database e2, tabella e2.x
        static const int expect[NSTEP + 1][8] = {
            { -1, 0, 0, 0, -1, -1, 0, 0 },
            {  0, 0, 0, 0, -1, -1, 0, 0 },
            {  2, 0, 0, 0, -1, -1, 0, 0 },
            {  2, 1, 0, 0, -1, -1, 0, 0 },
            {  2, 1, 1, 0, -1, -1, 0, 0 },
            {  2, 1, 1, 1, -1, -1, 0, 0 },
            {  2, 1, 1, 1,  0, -1, 0, 0 },
            {  2, 1, 1, 1,  1, -1, 0, 0 },
            {  2, 1, 1, 1, -1,  1, 0, 0 },
            {  2, 1, 1, 1, -1,  1, 1, 0 },
            {  2, 1, 1, 1, -1,  1, 1, 1 },
            {  2, 1, 1, 1, -1, -1, 1, 1 },
            {  2, 1, 1, 1, -1, -1, 0, 0 },
            {  0, 1, 1, 1, -1, -1, 0, 0 },
            {  1, 1, 1, 1, -1, -1, 0, 0 },
        };
        sh("rm -rf " BASE "_ddl && mkdir -p " BASE "_ddl");
        if (db_init(BASE "_ddl")) { ok("CREATE DATABASE d"); db_shutdown(); }
        int points = 0, ddl_done = 0, bad = 0;
        for (int k = 1; k < 3000 && !ddl_done; k++) {
            sh("rm -rf " WORK " && cp -r " BASE "_ddl " WORK);
            remove(POWER_JOURNAL);
            remove("sv_dur_commits");
            pid_t pp = fork();
            if (pp == 0) {
                if (!db_init(WORK)) _exit(2);
                ok("USE d");
                ok("SET GLOBAL synchronous = FULL");
                g_power = true;
                g_power_at = k;
                for (int i = 0; i < NSTEP; i++) {
                    if (!ok(steps[i])) { g_power = false; _exit(4); }
                    FILE* cf = fopen("sv_dur_commits", "a");
                    if (cf) { fprintf(cf, "%d\n", i); fclose(cf); }
                }
                g_power = false;
                _exit(3);
            }
            int ps;
            waitpid(pp, &ps, 0);
            if (WIFEXITED(ps) && WEXITSTATUS(ps) == 4) { CHECK(false, "DDL workload: a statement failed without a power cut (k=%d)", k); break; }
            if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) ddl_done = 1;
            power_restore();
            int done = 0, x;
            FILE* cf = fopen("sv_dur_commits", "r");
            while (cf && fscanf(cf, "%d", &x) == 1) done = x + 1;
            if (cf) fclose(cf);
            if (!db_init(WORK)) { bad++; CHECK(false, "DDL: restart after a power cut at write %d: %s", k, db_init_error()); continue; }
            ok("USE d");
            int got[8];
            got[0] = (int)num("SELECT COUNT(*) FROM a");
            got[1] = num("SELECT COUNT(w) FROM a") >= 0;
            got[2] = 0;
            QueryResult* ir = q("SHOW INDEX FROM a");
            for (int i = 0; ir && ir->success && i < ir->num_rows; i++)
                for (int j = 0; j < ir->num_cols; j++)
                    if (!ir->rows[i].cells[j].is_null && !strcmp(ir->rows[i].cells[j].value, "ia")) got[2] = 1;
            db_result_free(ir);
            got[3] = num("SELECT COUNT(*) FROM va") >= 0;
            got[4] = (int)num("SELECT COUNT(*) FROM b");
            got[5] = (int)num("SELECT COUNT(*) FROM c");
            got[6] = 0;
            QueryResult* dr = q("SHOW DATABASES");
            for (int i = 0; dr && dr->success && i < dr->num_rows; i++)
                if (!dr->rows[i].cells[0].is_null && !strcmp(dr->rows[i].cells[0].value, "e2")) got[6] = 1;
            db_result_free(dr);
            got[7] = num("SELECT COUNT(*) FROM e2.x") >= 0;
            bool match = !memcmp(got, expect[done], sizeof(got)) || (done < NSTEP && !memcmp(got, expect[done + 1], sizeof(got)));
            if (!match) bad++;
            CHECK(match, "DDL power cut at write %d: %d statements confirmed, schema {a=%d w=%d ia=%d va=%d b=%d c=%d e2=%d x=%d}",
                  k, done, got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7]);
            // il catalogo recuperato è stato salvato: un secondo avvio senza log vede lo stesso schema
            db_shutdown();
            if (db_init(WORK)) {
                ok("USE d");
                CHECK((int)num("SELECT COUNT(*) FROM a") == got[0], "DDL power cut at write %d: same schema after a second restart", k);
                db_shutdown();
            }
            points++;
            if (bad > 5) break;
        }
        CHECK(ddl_done, "the DDL workload eventually completes before the power cut");
        printf("DDL power cut: %d points checked, %d bad\n", points, bad);
    }

    // ── 9b. synchronous = NORMAL: il DDL è nel file del log anche senza fsync, un processo che cade non lo perde ──
    {
        sh("rm -rf " WORK " && cp -r " BASE "_ddl " WORK);
        pid_t pp = fork();
        if (pp == 0) {
            if (!db_init(WORK)) _exit(2);
            ok("USE d");
            for (int i = 0; i < 20; i++) { char sq[120]; snprintf(sq, sizeof(sq), "CREATE TABLE n%d (id INT, s VARCHAR(10))", i); if (!ok(sq)) _exit(4); }
            if (!ok("DROP TABLE n3") || !ok("ALTER TABLE n4 ADD COLUMN z INT")) _exit(4);
            _exit(0);                                         // niente db_shutdown: il catalogo sul file è quello di prima
        }
        int ps;
        waitpid(pp, &ps, 0);
        CHECK(WIFEXITED(ps) && WEXITSTATUS(ps) == 0, "DDL workload in NORMAL mode ran");
        CHECK(db_init(WORK), "restart after a crash with DDL only in the log: %s", db_init_error());
        ok("USE d");
        CHECK(num("SELECT COUNT(*) FROM n0") == 0 && num("SELECT COUNT(*) FROM n19") == 0 && num("SELECT COUNT(*) FROM n3") == -1 &&
              num("SELECT COUNT(z) FROM n4") == 0, "tables created, dropped and altered before the crash are recovered from the log");
        db_shutdown();
        sh("rm -rf " BASE "_ddl");
    }

    // ── 9c. P1.11: limiti del catalogo e costo del DDL — 300 colonne, 2 000 tabelle, 1 000 CREATE TABLE in meno di un
    //        secondo (qui 5 s di margine per la CI), memoria del motore all'avvio ──
    {
        sh("rm -rf " WORK " && mkdir -p " WORK);
        CHECK(db_init(WORK), "init for the catalog limits");
        ok("CREATE DATABASE big");
        ok("USE big");
        static char wide[20000];
        int at = snprintf(wide, sizeof(wide), "CREATE TABLE wide (id INT PRIMARY KEY");
        for (int i = 1; i < 300; i++) at += snprintf(wide + at, sizeof(wide) - (size_t)at, ", c%d VARCHAR(10)", i);
        snprintf(wide + at, sizeof(wide) - (size_t)at, ")");
        CHECK(ok(wide), "CREATE TABLE with 300 columns");
        CHECK(ok("INSERT INTO wide (id, c1, c299) VALUES (1, 'first', 'last')"), "row into the 300-column table");
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int made = 0;
        for (int i = 0; i < 2000; i++) {
            char sq[200];
            snprintf(sq, sizeof(sq), "CREATE TABLE t%04d (id INT PRIMARY KEY AUTO_INCREMENT, name VARCHAR(50), price DECIMAL(10,2))", i);
            if (ok(sq)) made++;
            if (i == 999) clock_gettime(CLOCK_MONOTONIC, &t1);
        }
        double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        CHECK(made == 2000, "2 000 tables in one database (%d created)", made);
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
        CHECK(ms < 5000, "1 000 CREATE TABLE in %.0f ms", ms);   // (sotto ASan i tempi non valgono; 5 s: i runner condivisi della CI sono lenti)
#endif
        printf("1000 CREATE TABLE: %.0f ms\n", ms);
        db_shutdown();
        pid_t pp = fork();
        if (pp == 0) {                                        // processo nuovo: memoria del solo avvio del motore
            long before = 0, after = 0;
            char line[256];
            FILE* f = fopen("/proc/self/status", "r");
            while (f && fgets(line, sizeof(line), f)) if (!strncmp(line, "VmRSS:", 6)) before = atol(line + 6);
            if (f) fclose(f);
            if (!db_init(WORK)) _exit(2);
            f = fopen("/proc/self/status", "r");
            while (f && fgets(line, sizeof(line), f)) if (!strncmp(line, "VmRSS:", 6)) after = atol(line + 6);
            if (f) fclose(f);
            ok("USE big");
            bool good = num("SELECT COUNT(*) FROM t1999") == 0 && num("SELECT COUNT(*) FROM wide WHERE c299 = 'last'") == 1;
            printf("engine start with 2 001 tables: +%ld KB resident\n", after - before);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
            _exit(!good ? 5 : 0);                             // sotto ASan/TSan la memoria non è confrontabile
#else
            _exit(!good ? 5 : after - before >= 20 * 1024 ? 6 : 0);
#endif
        }
        int ps;
        waitpid(pp, &ps, 0);
        CHECK(WIFEXITED(ps) && WEXITSTATUS(ps) == 0, "restart with 2 001 tables reads them back in under 20 MB of memory (exit %d)",
              WIFEXITED(ps) ? WEXITSTATUS(ps) : -1);
    }

    // ── 10. P1.6: indici su disco. Alla chiusura gli indici in memoria diventano B+tree; dopo il riavvio una ricerca
    //        per chiave legge poche pagine e non ricostruisce l'indice; una scrittura li invalida (anche dopo una
    //        caduta), ALTER li rende inutilizzabili, una pagina danneggiata fa ripiegare sulla lettura della tabella ──
    {
        #define TB BASE "_tree"
        sh("rm -rf " TB " && mkdir -p " TB);
        CHECK(db_init(TB), "init for the on-disk index tests");
        ok("CREATE DATABASE d"); ok("USE d");
        ok("CREATE TABLE big (id INT PRIMARY KEY, email VARCHAR(40) UNIQUE, pad VARCHAR(300))");
        ok("BEGIN");
        for (int i = 1; i <= 20000; i++) {
            char q2[500];
            snprintf(q2, sizeof(q2), "INSERT INTO big VALUES (%d, 'User%d@Example.com', '%0280d')", i, i, i);
            ok(q2);
        }
        ok("COMMIT");
        CHECK(num("SELECT LENGTH(pad) FROM big WHERE id = 777") == 280 && num("SELECT id FROM big WHERE email = 'User9@Example.com'") == 9,
              "lookups build the in-memory indexes (id, email)");
        db_shutdown();                                         // chiusura: gli alberi vanno su disco
        CHECK(db_init(TB), "reopen with on-disk indexes");
        ok("USE d");
        long long m0 = stat_num("buffer_misses");
        CHECK(num("SELECT id FROM big WHERE id = 15000") == 15000, "primary-key lookup after restart");
        long long m1 = stat_num("buffer_misses");
        CHECK(m1 - m0 <= 4 && stat_num("in_memory_indexes") == 0, "the lookup read %lld pages and built no in-memory index", m1 - m0);
        printf("on-disk index: primary-key lookup after restart read %lld pages (table of 20 000 rows, ~1 600 pages)\n", m1 - m0);
        CHECK(num("SELECT id FROM big WHERE email = 'User12345@Example.com'") == 12345, "text key through the on-disk index");
        CHECK(num("SELECT COUNT(*) FROM big WHERE id = 20001") == 0 && num("SELECT COUNT(*) FROM big WHERE email = 'nobody'") == 0, "absent keys");
        QueryResult* er = q("EXPLAIN SELECT * FROM big WHERE id = 42");
        bool on_disk = false;
        for (int i = 0; er && er->success && i < er->num_rows; i++)
            for (int j = 0; j < er->num_cols; j++) if (!er->rows[i].cells[j].is_null && strstr(er->rows[i].cells[j].value, "B+tree on disk")) on_disk = true;
        db_result_free(er);
        CHECK(on_disk, "EXPLAIN shows the B+tree on disk");
        // un DDL butta gli indici in memoria: dopo un import seguito da CREATE INDEX la chiusura li costruisce lo stesso
        // (prima nessun albero: dopo ogni riavvio la prima ricerca ricostruiva l'indice leggendo tutta la tabella)
        ok("CREATE TABLE imp (id INT PRIMARY KEY, k INT, pad VARCHAR(100))");
        ok("BEGIN");
        for (int i = 1; i <= 5000; i++) { char q2[200]; snprintf(q2, sizeof(q2), "INSERT INTO imp VALUES (%d, %d, 'x')", i, i * 3); ok(q2); }
        ok("COMMIT");
        ok("CREATE INDEX imp_k ON imp (k)");
        // P1.15: colonna intera con negativi e NULL, per intervalli e ORDER BY dall'albero dopo il riavvio
        ok("CREATE TABLE ordn (id INT PRIMARY KEY, v INT)");
        for (int i = 1; i <= 300; i++) {
            char q2[120];
            if (i % 10 == 0) snprintf(q2, sizeof(q2), "INSERT INTO ordn VALUES (%d, NULL)", i);
            else snprintf(q2, sizeof(q2), "INSERT INTO ordn VALUES (%d, %d)", i, (i * 37) % 200 - 100);
            ok(q2);
        }
        ok("CREATE INDEX ordn_v ON ordn (v)");
        // P1.15: colonne con molti doppioni (più di 600 righe per valore): albero con una voce per riga
        ok("CREATE TABLE dupt (id INT PRIMARY KEY, st VARCHAR(20), g INT)");
        ok("BEGIN");
        for (int i = 1; i <= 3000; i++) {
            char q2[160];
            snprintf(q2, sizeof(q2), "INSERT INTO dupt VALUES (%d, '%s', %d)", i, i % 3 == 0 ? "Published" : i % 3 == 1 ? "draft" : "trash", i % 4);
            ok(q2);
        }
        ok("COMMIT");
        ok("CREATE INDEX dupt_st ON dupt (st)");
        ok("CREATE INDEX dupt_g ON dupt (g)");
        // P1.15: chiavi di testo in ordine (DATE, DATETIME, testo binario e senza maiuscole con accenti) e BIGINT UNSIGNED
        ok("CREATE TABLE txk (id INT PRIMARY KEY, d DATE NOT NULL, t DATETIME, s VARCHAR(40) COLLATE utf8mb4_bin NOT NULL, "
           "c VARCHAR(40) COLLATE utf8mb4_general_ci NOT NULL, u BIGINT UNSIGNED, pad VARCHAR(200))");
        ok("BEGIN");
        for (int i = 1; i <= 3000; i++) {
            static const char* sp[] = { "a", "B", "c", "D", "é", "Z", "b", "É" };
            static const char* cp[] = { "àbaco", "Abete", "ÉLAN", "elmo", "Zeta", "zucca", "Ølga", "ÿ", "abete" };
            char q2[600], tv[40], uv[32];
            if (i % 10 == 0) snprintf(tv, sizeof(tv), "NULL");
            else snprintf(tv, sizeof(tv), "'%04d-%02d-%02d %02d:%02d:00'", 2000 + i % 25, 1 + i % 12, 1 + i % 28, i % 24, i % 60);
            if (i == 1500) snprintf(uv, sizeof(uv), "18446744073709551615");
            else if (i == 1501) snprintf(uv, sizeof(uv), "9223372036854775808");
            else if (i == 1502) snprintf(uv, sizeof(uv), "10000000000000000000");
            else if (i % 9 == 0) snprintf(uv, sizeof(uv), "NULL");
            else snprintf(uv, sizeof(uv), "%d", i * 1000);
            if (i == 77) snprintf(q2, sizeof(q2), "INSERT INTO txk VALUES (%d, '2000-01-01', %s, '', '', %s, '%0150d')", i, tv, uv, 0);
            else snprintf(q2, sizeof(q2), "INSERT INTO txk VALUES (%d, '%04d-%02d-%02d', %s, '%s%04d', '%s%04d', %s, '%0150d')", i,
                          2000 + (i * 7) % 25, 1 + (i * 5) % 12, 1 + (i * 3) % 28, tv, sp[i % 8], (i * 13) % 997, cp[i % 9], i, uv, i);
            ok(q2);
        }
        ok("COMMIT");
        ok("CREATE INDEX txk_d ON txk (d)");
        ok("CREATE INDEX txk_t ON txk (t)");
        ok("CREATE INDEX txk_s ON txk (s)");
        ok("CREATE INDEX txk_c ON txk (c)");
        ok("CREATE INDEX txk_u ON txk (u)");
        db_shutdown();
        CHECK(db_init(TB), "reopen after import + CREATE INDEX");
        ok("USE d");
        long long i0 = stat_num("buffer_misses");
        CHECK(num("SELECT k FROM imp WHERE id = 4321") == 12963 && num("SELECT id FROM imp WHERE k = 300") == 100, "lookups after the import");
        long long i1 = stat_num("buffer_misses");
        CHECK(i1 - i0 <= 10 && stat_num("in_memory_indexes") == 0, "both through on-disk trees: %lld pages, %lld in-memory indexes",
              i1 - i0, stat_num("in_memory_indexes"));
        // P1.15: alberi con chiavi intere in ordine numerico: intervalli e ORDER BY ... LIMIT dall'albero
        {
            static char got[8192], want[256];
            #define TXT(sql, out) do { QueryResult* r_ = q(sql); size_t o_ = 0; out[0] = 0; \
                for (int i_ = 0; r_ && r_->success && i_ < r_->num_rows && o_ + 32 < sizeof(out); i_++) \
                    o_ += (size_t)snprintf(out + o_, sizeof(out) - o_, "%s%s", i_ ? "," : "", \
                                           r_->rows[i_].cells[0].is_null ? "N" : r_->rows[i_].cells[0].value); \
                db_result_free(r_); } while (0)
            long long t0 = stat_num("buffer_misses");
            TXT("SELECT id FROM imp ORDER BY id DESC LIMIT 4", got);
            CHECK(!strcmp(got, "5000,4999,4998,4997"), "ORDER BY id DESC LIMIT through the tree: %s", got);
            TXT("SELECT id FROM imp ORDER BY id LIMIT 3 OFFSET 2", got);
            CHECK(!strcmp(got, "3,4,5"), "ORDER BY id LIMIT OFFSET: %s", got);
            TXT("SELECT k FROM imp WHERE id % 7 = 0 ORDER BY k DESC LIMIT 3", got);
            CHECK(!strcmp(got, "14994,14973,14952"), "with a filter: %s", got);
            TXT("SELECT id FROM imp WHERE id BETWEEN 998 AND 1002", got);
            CHECK(!strcmp(got, "998,999,1000,1001,1002"), "range on the tree: %s", got);
            TXT("SELECT id FROM imp WHERE k > 14990 AND k <= 14997", got);
            CHECK(!strcmp(got, "4997,4998,4999"), "open and closed bounds: %s", got);
            long long t1 = stat_num("buffer_misses");
            CHECK(t1 - t0 < 200 && stat_num("in_memory_indexes") == 0, "read through the trees: %lld pages, %lld in-memory indexes",
                  t1 - t0, stat_num("in_memory_indexes"));
            // negativi in ordine numerico (DESC), intervallo sui negativi
            QueryResult* all = q("SELECT v FROM ordn WHERE v IS NOT NULL");
            int vals[400], nv = 0;
            for (int i = 0; all && all->success && i < all->num_rows && nv < 400; i++) vals[nv++] = atoi(all->rows[i].cells[0].value);
            db_result_free(all);
            for (int x = 0; x < nv; x++) for (int y = x + 1; y < nv; y++) if (vals[y] > vals[x]) { int t = vals[x]; vals[x] = vals[y]; vals[y] = t; }
            snprintf(want, sizeof(want), "%d,%d,%d", vals[0], vals[1], vals[2]);
            TXT("SELECT v FROM ordn ORDER BY v DESC LIMIT 3", got);
            CHECK(!strcmp(got, want), "negative and positive keys, DESC: %s (want %s)", got, want);
            snprintf(want, sizeof(want), "%d,%d", vals[nv - 2], vals[nv - 1]);
            TXT("SELECT v FROM ordn WHERE v < 0 ORDER BY v DESC LIMIT 400 OFFSET 0", got);
            const char* tail2 = strrchr(got, ',');
            CHECK(tail2 && atoi(tail2 + 1) == vals[nv - 1], "smallest negative last in DESC: %s", tail2 ? tail2 + 1 : got);
            int cnt = 0;
            for (int i = 0; i < nv; i++) if (vals[i] >= -100 && vals[i] <= -90) cnt++;
            CHECK(num("SELECT COUNT(*) FROM ordn WHERE v BETWEEN -100 AND -90") == cnt, "negative range: %lld (want %d)",
                  num("SELECT COUNT(*) FROM ordn WHERE v BETWEEN -100 AND -90"), cnt);
            // MIN / MAX dall'albero (anche con un filtro e su una colonna con NULL); nessuna riga: NULL
            CHECK(num("SELECT MAX(id) FROM imp") == 5000 && num("SELECT MIN(k) FROM imp") == 3 &&
                  num("SELECT MAX(k) FROM imp WHERE id % 7 = 0") == 14994, "MIN / MAX through the tree");
            CHECK(num("SELECT MAX(v) FROM ordn") == vals[0] && num("SELECT MIN(v) FROM ordn") == vals[nv - 1], "MIN / MAX over a column with NULLs");
            QueryResult* mx = q("SELECT MAX(id) FROM imp WHERE id > 99999");
            CHECK(mx && mx->success && mx->num_rows == 1 && mx->rows[0].cells[0].is_null, "MAX over no rows is NULL");
            db_result_free(mx);
            // NULL: ultimi in DESC (l'albero finisce prima: la lettura normale), primi in ASC (non dall'albero)
            QueryResult* tail = q("SELECT v FROM ordn ORDER BY v DESC LIMIT 1 OFFSET 299");
            CHECK(tail && tail->success && tail->num_rows == 1 && tail->rows[0].cells[0].is_null, "DESC: the last row is NULL");
            db_result_free(tail);
            // molti doppioni: ricerche e intervalli dall'albero con una voce per riga, senza indici in memoria
            long long d0 = stat_num("buffer_misses");
            {   // stesso risultato della lettura della tabella (CONCAT: niente indice), qualunque sia la collation
                long long via = num("SELECT COUNT(*) FROM dupt WHERE st = 'published'"), scan = num("SELECT COUNT(*) FROM dupt WHERE CONCAT(st, '') = 'published'");
                long long via2 = num("SELECT COUNT(*) FROM dupt WHERE st = 'Published'");
                CHECK(via == scan && via2 == 1000 && num("SELECT COUNT(*) FROM dupt WHERE st = 'draft'") == 1000 &&
                      num("SELECT COUNT(*) FROM dupt WHERE st = 'nope'") == 0, "text key with 1 000 rows each: %lld (scan %lld), %lld", via, scan, via2);
            }
            CHECK(num("SELECT COUNT(*) FROM dupt WHERE g = 2") == 750 && num("SELECT SUM(id) FROM dupt WHERE g = 0") == 1126500 &&
                  num("SELECT COUNT(*) FROM dupt WHERE g BETWEEN 1 AND 2") == 1500, "integer key with 750 rows each, and a range");
            TXT("SELECT g FROM dupt ORDER BY g DESC LIMIT 2", got);
            CHECK(!strcmp(got, "3,3"), "ORDER BY over a duplicate-key tree: %s", got);
            long long d1 = stat_num("buffer_misses");
            CHECK(stat_num("in_memory_indexes") == 0, "no in-memory index built for them (%lld pages read)", d1 - d0);
            QueryResult* asc = q("SELECT v FROM ordn ORDER BY v LIMIT 1");
            CHECK(asc && asc->success && asc->num_rows == 1 && asc->rows[0].cells[0].is_null, "ASC on a nullable column: NULL first");
            db_result_free(asc);
            // chiavi di testo: prima solo le letture dall'albero (pagine contate), poi i confronti con la lettura normale
            long long x0 = stat_num("buffer_misses");
            TXT("SELECT c FROM txk ORDER BY c DESC LIMIT 3", got);
            TXT("SELECT s FROM txk ORDER BY s LIMIT 3", got);
            TXT("SELECT MAX(d) FROM txk", got);
            TXT("SELECT MIN(t) FROM txk", got);
            TXT("SELECT COUNT(*) FROM txk WHERE c BETWEEN 'elmo0100' AND 'elmo0200'", got);
            long long x1 = stat_num("buffer_misses");
            CHECK(x1 - x0 < 60 && stat_num("in_memory_indexes") == 0, "text keys read through the trees: %lld pages (table ~130), %lld in-memory indexes",
                  x1 - x0, stat_num("in_memory_indexes"));
            txk_checks(true);
            #undef TXT
        }
        // una scrittura invalida gli alberi: i valori nuovi si trovano
        ok("UPDATE big SET email = 'changed@example.com' WHERE id = 5");
        CHECK(num("SELECT id FROM big WHERE email = 'changed@example.com'") == 5 && num("SELECT COUNT(*) FROM big WHERE email = 'user5@example.com'") == 0,
              "after a write the lookup sees the new value (tree invalidated)");
        db_shutdown();
        CHECK(db_init(TB), "reopen after the write");
        ok("USE d");
        CHECK(num("SELECT id FROM big WHERE email = 'changed@example.com'") == 5 && stat_num("in_memory_indexes") == 0,
              "the tree written at the last shutdown has the new value");
        db_shutdown();
        // caduta subito dopo una scrittura: il recupero rifà l'azzeramento degli alberi, il valore nuovo si trova
        pid_t cp = fork();
        if (cp == 0) {
            if (!db_init(TB)) _exit(2);
            ok("USE d");
            ok("SET GLOBAL synchronous = FULL");
            if (!ok("DELETE FROM big WHERE id = 7") || !ok("INSERT INTO big VALUES (30000, 'late@example.com', 'x')")) _exit(4);
            _exit(0);                                          // niente chiusura
        }
        int cst;
        waitpid(cp, &cst, 0);
        CHECK(WIFEXITED(cst) && WEXITSTATUS(cst) == 0, "writes before the crash");
        CHECK(db_init(TB), "restart after a crash with trees on disk");
        ok("USE d");
        CHECK(num("SELECT COUNT(*) FROM big WHERE id = 7") == 0 && num("SELECT id FROM big WHERE email = 'late@example.com'") == 30000 &&
              num("SELECT id FROM big WHERE id = 30000") == 30000, "after the crash the trees are not used: deleted and inserted rows seen");
        db_shutdown();
        // ALTER (tabella riscritta): l'albero non vale più
        CHECK(db_init(TB), "reopen for ALTER");
        ok("USE d");
        CHECK(num("SELECT id FROM big WHERE id = 30000") == 30000, "tree rebuilt at the previous shutdown");
        ok("ALTER TABLE big ADD COLUMN extra INT DEFAULT 3");
        CHECK(num("SELECT extra FROM big WHERE id = 19999") == 3, "after ALTER TABLE the lookup reads the rewritten table");
        // P1.15: scritture dopo un riavvio con gli alberi: l'indice in memoria parte dall'albero (pigro), niente
        // lettura della tabella; duplicati e AUTO_INCREMENT controllati; alla chiusura l'albero nuovo unisce tutto
        CHECK(num("SELECT id FROM big WHERE id = 1") == 1 && num("SELECT id FROM big WHERE email = 'User3@Example.com'") == 3,
              "indexes of the rewritten table built");
        ok("CREATE TABLE ai (id INT PRIMARY KEY AUTO_INCREMENT, v INT)");
        ok("BEGIN");
        for (int i = 0; i < 100; i++) ok("INSERT INTO ai (v) VALUES (1)");
        ok("COMMIT");
        db_shutdown();
        CHECK(db_init(TB), "reopen for writes over on-disk indexes");
        ok("USE d");
        long long w0 = stat_num("buffer_misses");
        CHECK(ok("INSERT INTO big (id, email, pad) VALUES (50001, 'new@example.com', 'p')"), "insert after restart");
        CHECK(ok("UPDATE big SET email = 'upd@example.com' WHERE id = 1234"), "update after restart");
        CHECK(ok("DELETE FROM big WHERE id = 4321"), "delete after restart");
        CHECK(err_has("INSERT INTO big (id, email, pad) VALUES (50001, 'other@example.com', 'p')", "uplicate"), "duplicate primary key refused");
        CHECK(err_has("INSERT INTO big (id, email, pad) VALUES (50002, 'User2000@Example.com', 'p')", "uplicate"), "duplicate unique value refused");
        CHECK(num("SELECT id FROM big WHERE id = 50001") == 50001 && num("SELECT id FROM big WHERE email = 'upd@example.com'") == 1234 &&
              num("SELECT COUNT(*) FROM big WHERE id = 4321") == 0 && num("SELECT COUNT(*) FROM big WHERE email = 'User1234@Example.com'") == 0 &&
              num("SELECT id FROM big WHERE email = 'User1235@Example.com'") == 1235, "lookups see the writes");
        long long w1 = stat_num("buffer_misses");
        printf("on-disk index: 3 writes, 2 refused duplicates and 5 lookups after restart read %lld pages (table ~1 600)\n", w1 - w0);
        CHECK(w1 - w0 < 200, "no full table scan after writes (%lld pages read)", w1 - w0);
        CHECK(ok("INSERT INTO ai (v) VALUES (2)") && num("SELECT id FROM ai WHERE v = 2") == 101, "AUTO_INCREMENT continues from the tree's maximum");
        // P1.15: dopo le scritture intervalli, ORDER BY ... LIMIT e MIN/MAX uniscono l'albero e le modifiche in memoria
        // (prima: lettura di tutta la tabella)
        {
            static char got[4096];
            #define TXT(sql, out) do { QueryResult* r_ = q(sql); size_t o_ = 0; out[0] = 0; \
                for (int i_ = 0; r_ && r_->success && i_ < r_->num_rows && o_ + 32 < sizeof(out); i_++) \
                    o_ += (size_t)snprintf(out + o_, sizeof(out) - o_, "%s%s", i_ ? "," : "", \
                                           r_->rows[i_].cells[0].is_null ? "N" : r_->rows[i_].cells[0].value); \
                db_result_free(r_); } while (0)
            ok("INSERT INTO imp VALUES (5001, 15003, 'x')");      // prima scrittura: indici pigri
            long long l0 = stat_num("buffer_misses");
            TXT("SELECT id FROM imp ORDER BY id DESC LIMIT 3", got);
            CHECK(!strcmp(got, "5001,5000,4999"), "after writes, DESC LIMIT merges the new key: %s", got);
            ok("DELETE FROM imp WHERE id = 5000");
            ok("INSERT INTO imp VALUES (-5, -15, 'x'), (25000, 75000, 'x')");
            ok("DELETE FROM imp WHERE id IN (1, 2, 4321)");
            TXT("SELECT id FROM imp ORDER BY id DESC LIMIT 4", got);
            CHECK(!strcmp(got, "25000,5001,4999,4998"), "deleted key hidden, new key interleaved: %s", got);
            TXT("SELECT id FROM imp ORDER BY id LIMIT 3", got);
            CHECK(!strcmp(got, "-5,3,4"), "ASC: negative new key first, deleted base keys skipped: %s", got);
            TXT("SELECT id FROM imp WHERE id BETWEEN 4319 AND 4323", got);
            CHECK(!strcmp(got, "4319,4320,4322,4323"), "range skips a deleted key: %s", got);
            TXT("SELECT id FROM imp WHERE id >= 4998 AND id < 30000", got);
            CHECK(!strcmp(got, "4998,4999,5001,25000"), "range with new keys: %s", got);
            ok("UPDATE imp SET id = 4321 WHERE id = 3");
            TXT("SELECT id FROM imp WHERE id BETWEEN 4320 AND 4322", got);
            CHECK(!strcmp(got, "4320,4321,4322"), "key moved by an UPDATE: %s", got);
            TXT("SELECT k FROM imp WHERE k BETWEEN 2 AND 13 ORDER BY k", got);
            CHECK(!strcmp(got, "9,12"), "secondary key: deleted rows gone, moved row kept: %s", got);
            CHECK(num("SELECT MIN(id) FROM imp") == -5 && num("SELECT MAX(id) FROM imp") == 25000 &&
                  num("SELECT MAX(id) FROM imp WHERE id % 7 = 0") == 4998 && num("SELECT MIN(k) FROM imp") == -15 &&
                  num("SELECT MAX(k) FROM imp") == 75000, "MIN / MAX after writes");
            long long l1 = stat_num("buffer_misses");
            printf("on-disk index: ordered reads after writes read %lld pages\n", l1 - l0);
            CHECK(l1 - l0 < 20, "no full table scan for ranges / ORDER BY / MIN-MAX after writes (%lld pages)", l1 - l0);
            // albero con una voce per riga (molti doppioni)
            ok("UPDATE dupt SET g = 9 WHERE id = 1");
            ok("DELETE FROM dupt WHERE id = 4");
            CHECK(num("SELECT COUNT(*) FROM dupt WHERE g BETWEEN 1 AND 2") == 1499 && num("SELECT COUNT(*) FROM dupt WHERE g BETWEEN 0 AND 0") == 749 &&
                  num("SELECT COUNT(*) FROM dupt WHERE g >= 3") == 751, "duplicate-key tree: ranges after writes");
            TXT("SELECT g FROM dupt ORDER BY g DESC LIMIT 3", got);
            CHECK(!strcmp(got, "9,3,3"), "duplicate-key tree: DESC LIMIT after writes: %s", got);
            CHECK(num("SELECT MIN(g) FROM dupt") == 0 && num("SELECT MAX(g) FROM dupt") == 9, "duplicate-key tree: MIN / MAX after writes");
            // chiavi di testo dopo le scritture: l'albero e le modifiche in memoria insieme
            ok("INSERT INTO txk VALUES (4001, '2030-12-31', '2031-01-01 00:00:00', 'zzz', 'Zzzz', 18446744073709551614, 'x')");
            ok("INSERT INTO txk VALUES (4002, '1999-01-01', '1999-01-01 00:00:00', '', 'ÀAA', 1, 'x')");
            ok("INSERT INTO txk VALUES (4003, '2010-05-05', NULL, 'B0500', 'elmo0150x', NULL, 'x')");
            ok("DELETE FROM txk WHERE id IN (77, 1500, 2000, 2001)");
            ok("UPDATE txk SET c = 'Abete0000', s = 'c0000', d = '2005-03-01' WHERE id = 5");
            ok("UPDATE txk SET u = 9223372036854775807 WHERE id = 1501");
            long long y0 = stat_num("buffer_misses");
            TXT("SELECT c FROM txk ORDER BY c DESC LIMIT 2", got);
            CHECK(!strcmp(got, "Zzzz,zucca2993"), "text key after writes, DESC LIMIT: %s", got);
            CHECK(num("SELECT COUNT(*) FROM txk WHERE c BETWEEN 'elmo0100' AND 'elmo0200'") == 12, "text range after writes: %lld",
                  num("SELECT COUNT(*) FROM txk WHERE c BETWEEN 'elmo0100' AND 'elmo0200'"));
            long long y1 = stat_num("buffer_misses");
            printf("on-disk index: text keys after writes read %lld pages\n", y1 - y0);
            CHECK(y1 - y0 < 60, "text keys after writes without a full scan (%lld pages)", y1 - y0);
            // BIGINT UNSIGNED: valori da 2^63 salvati negativi, niente ordine dall'albero (lettura normale, risultato giusto)
            TXT("SELECT u FROM txk ORDER BY u DESC LIMIT 3", got);
            CHECK(!strcmp(got, "18446744073709551614,10000000000000000000,9223372036854775807"), "BIGINT UNSIGNED after writes: %s", got);
            {   // stessi controlli del riavvio, con i valori nuovi (MAX(u) diverso: quelli fissi non valgono più)
                char gb[256];
                col0("SELECT MAX(u) FROM txk", gb, sizeof(gb));
                CHECK(!strcmp(gb, "18446744073709551614"), "BIGINT UNSIGNED MAX after writes: %s", gb);
            }
            txk_checks(false);
            #undef TXT
        }
        // P1.15: checkpoint dopo poche scritture: l'albero nuovo è quello vecchio con le sole pagine toccate copiate
        // (copy-on-write), non una ricostruzione da tutte le chiavi. Anche l'albero con una voce per riga (dupt)
        CHECK(ok("CHECKPOINT"), "checkpoint that merges the writes so far");
        {
            long long p0 = stat_num("pages_written");
            ok("UPDATE big SET email = 'cow@example.com' WHERE id = 777");
            ok("INSERT INTO big (id, email, pad) VALUES (50003, 'cow2@example.com', 'p')");
            ok("UPDATE dupt SET st = 'draft' WHERE id = 3");
            ok("DELETE FROM dupt WHERE id = 5");
            CHECK(ok("CHECKPOINT"), "checkpoint after four writes");
            long long p1 = stat_num("pages_written");
            printf("on-disk index: checkpoint after 4 writes on trees of 20 000 and 3 000 rows wrote %lld pages\n", p1 - p0);
            CHECK(p1 - p0 < 60, "copy-on-write update of the trees, not a rebuild (%lld pages)", p1 - p0);
        }
        db_shutdown();
        CHECK(db_init(TB), "reopen after writes over on-disk indexes");
        ok("USE d");
        CHECK(num("SELECT id FROM big WHERE id = 50001") == 50001 && num("SELECT id FROM big WHERE email = 'upd@example.com'") == 1234 &&
              num("SELECT COUNT(*) FROM big WHERE id = 4321") == 0 && num("SELECT id FROM big WHERE email = 'User17@Example.com'") == 17 &&
              stat_num("in_memory_indexes") == 0, "the tree written at shutdown merges the base and the writes");
        CHECK(num("SELECT id FROM big WHERE email = 'cow@example.com'") == 777 && num("SELECT COUNT(*) FROM big WHERE email = 'User777@Example.com'") == 0 &&
              num("SELECT id FROM big WHERE email = 'cow2@example.com'") == 50003 && num("SELECT COUNT(*) FROM dupt WHERE st = 'Published'") == 999 &&
              num("SELECT COUNT(*) FROM dupt WHERE st = 'draft'") == 1000 && num("SELECT COUNT(*) FROM dupt WHERE st = 'trash'") == 999 &&
              num("SELECT COUNT(*) FROM dupt WHERE st = 'draft' AND id = 3") == 1, "trees updated in place are right after the restart");
        ok("DELETE FROM big WHERE id = 50003");                    // i controlli seguenti contano le righe di big
        CHECK(ok("INSERT INTO ai (v) VALUES (3)") && num("SELECT id FROM ai WHERE v = 3") == 102, "AUTO_INCREMENT after the merged tree");
        db_shutdown();
        // P1.15: caduta di corrente a ogni scrittura di due checkpoint che aggiornano gli alberi copy-on-write. Le
        // pagine vecchie non cambiano e tornano libere solo dopo il catalogo nuovo: dopo il recupero gli alberi
        // (vecchi o nuovi) danno le stesse righe della lettura completa, anche dopo un altro giro di scritture
        {
            #define TC BASE "_cow"
            // indice contro lettura completa (CONCAT impedisce l'indice); più valori in una sola lettura (T3)
            #define IDX(t, col, val) num("SELECT COUNT(*) FROM " t " WHERE " col " = '" val "'")
            #define SCAN(col, val) "SUM(CONCAT(" col ", '') = '" val "')"
            int points = 0, cdone = 0, bad = 0;
            for (int k = 1; k < 3000 && !cdone && bad < 3; k += (k < 120 ? 1 : 5)) {
                sh("rm -rf " TC " && cp -r " TB " " TC);
                remove(POWER_JOURNAL);
                pid_t pp = fork();
                if (pp == 0) {
                    if (!db_init(TC)) _exit(2);
                    ok("USE d");
                    ok("SET GLOBAL synchronous = FULL");
                    if (!ok("UPDATE big SET email = 'pc@example.com' WHERE id = 778") || !ok("DELETE FROM big WHERE id = 779") ||
                        !ok("INSERT INTO big (id, email, pad) VALUES (50004, 'pc2@example.com', 'p')") ||
                        !ok("UPDATE dupt SET st = 'trash' WHERE id = 7")) _exit(4);
                    g_power = true;
                    g_power_at = k;
                    ok("CHECKPOINT");
                    ok("UPDATE big SET email = 'pc3@example.com' WHERE id = 780");
                    ok("DELETE FROM dupt WHERE id = 8");
                    ok("CHECKPOINT");                                   // libera le pagine del primo
                    g_power = false;
                    _exit(3);
                }
                int ps;
                waitpid(pp, &ps, 0);
                if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) cdone = 1;
                power_restore();
                CHECK(WIFEXITED(ps) && WEXITSTATUS(ps) != 2 && WEXITSTATUS(ps) != 4, "writes before the power cut at write %d", k);
                if (!db_init(TC)) { CHECK(false, "restart after a power cut in a checkpoint at write %d: %s", k, db_init_error()); bad++; continue; }
                ok("USE d");
                bool good = true;
                for (int round = 0; round < 2 && good; round++) {
                    good = num("SELECT id FROM big WHERE email = 'pc@example.com'") == 778 && num("SELECT COUNT(*) FROM big WHERE id = 779") == 0 &&
                           num("SELECT id FROM big WHERE email = 'pc2@example.com'") == 50004 && num("SELECT COUNT(*) FROM dupt WHERE st = 'trash' AND id = 7") == 1 &&
                           num("SELECT " SCAN("email", "pc3@example.com") " * 10000000000 + " SCAN("email", "User780@Example.com") " * 100000 + "
                               SCAN("email", "User779@Example.com") " FROM big") ==
                               IDX("big", "email", "pc3@example.com") * 10000000000LL + IDX("big", "email", "User780@Example.com") * 100000 +
                               IDX("big", "email", "User779@Example.com") &&
                           num("SELECT " SCAN("st", "trash") " * 100000 + " SCAN("st", "draft") " FROM dupt") ==
                               IDX("dupt", "st", "trash") * 100000 + IDX("dupt", "st", "draft") &&
                           num("SELECT SUM(id) FROM big WHERE id BETWEEN 700 AND 900") == num("SELECT SUM(id) FROM big WHERE id + 0 BETWEEN 700 AND 900") &&
                           num("SELECT COUNT(*) FROM dupt WHERE id BETWEEN 1 AND 20") == num("SELECT COUNT(*) FROM dupt WHERE id + 0 BETWEEN 1 AND 20");
                    // un altro giro: scrittura, checkpoint (riusa le pagine liberate), riapertura
                    ok("UPDATE big SET email = 'pc4@example.com' WHERE id = 781");
                    ok("CHECKPOINT");
                    db_shutdown();
                    if (!db_init(TC)) { good = false; break; }
                    ok("USE d");
                    good = good && num("SELECT id FROM big WHERE email = 'pc4@example.com'") == 781 &&
                                  num("SELECT " SCAN("email", "User781@Example.com") " FROM big") == IDX("big", "email", "User781@Example.com");
                }
                CHECK(good, "power cut at write %d of a copy-on-write checkpoint: trees agree with the table after recovery", k);
                if (!good) bad++;
                db_shutdown();
                points++;
            }
            CHECK(cdone, "the two checkpoints eventually complete without a power cut");
            printf("on-disk index: power cut in a copy-on-write checkpoint, %d points checked\n", points);
            sh("rm -rf " TC);
            #undef IDX
            #undef SCAN
            #undef TC
        }
        // P1.24: kill -9 a metà di un carico misto su tabelle con gli alberi. Il recupero ricorda le righe toccate dopo
        // l'ultimo checkpoint: alla riapertura gli alberi restano in uso (pigri) con le sole righe toccate riapplicate,
        // e la prima ricerca legge poche pagine (prima: alberi buttati, lettura di tutta la tabella)
        {
            #define TK BASE "_kill"
            #define TK2 BASE "_kill2"
            #define SAMEK(t, w) (num("SELECT COUNT(*) FROM " t " WHERE " w) == num("SELECT COUNT(*) FROM " t "_scan WHERE " w))
            sh("rm -rf " TK " " TK2 " && cp -r " TB " " TK);
            pid_t kp = fork();
            if (kp == 0) {
                if (!db_init(TK)) _exit(2);
                ok("USE d");
                if (!ok("INSERT INTO big (id, email, pad) VALUES (60001, 'k1@example.com', 'p')") ||
                    !ok("UPDATE big SET email = 'k2@example.com' WHERE id = 1500") || !ok("DELETE FROM big WHERE id = 1501") ||
                    !ok("UPDATE big SET pad = REPEAT('m', 300) WHERE id = 2500") ||           // riga più lunga: può cambiare pagina
                    !ok("UPDATE dupt SET st = 'gone' WHERE id = 9") || !ok("DELETE FROM dupt WHERE id = 10")) _exit(4);
                ok("BEGIN");                                                              // annullata: niente deve restare
                ok("INSERT INTO big (id, email, pad) VALUES (60002, 'k3@example.com', 'p')");
                ok("DELETE FROM big WHERE id = 1503");
                ok("UPDATE big SET email = 'k4@example.com' WHERE id = 1504");
                ok("ROLLBACK");
                // tabella con gli alberi buttata e rifatta con lo stesso nome: gli alberi vecchi non valgono più
                if (!ok("DROP TABLE ai") || !ok("CREATE TABLE ai (id INT PRIMARY KEY AUTO_INCREMENT, v INT)") ||
                    !ok("INSERT INTO ai (v) VALUES (7)")) _exit(4);
                ok("BEGIN");                                                              // in corso al kill
                ok("INSERT INTO big (id, email, pad) VALUES (60003, 'k5@example.com', 'p')");
                ok("DELETE FROM big WHERE id = 1505");
                _exit(0);
            }
            int kst;
            waitpid(kp, &kst, 0);
            CHECK(WIFEXITED(kst) && WEXITSTATUS(kst) == 0, "mixed writes before kill -9 (status %d)", WIFEXITED(kst) ? WEXITSTATUS(kst) : -1);
            sh("cp -r " TK " " TK2);
            CHECK(db_init(TK), "restart after kill -9 over on-disk indexes: %s", db_init_error());
            ok("USE d");
            long long k0 = stat_num("buffer_misses");
            CHECK(num("SELECT id FROM big WHERE id = 15000") == 15000, "primary-key lookup after kill -9");
            long long k1 = stat_num("buffer_misses");
            printf("on-disk index: first lookup after kill -9 in a mixed load read %lld pages\n", k1 - k0);
            CHECK(k1 - k0 <= 4, "first lookup after kill -9 read %lld pages (at most 4)", k1 - k0);
            #define KILL_CHECKS(what) do { \
                ok("CREATE OR REPLACE VIEW big_scan AS SELECT id, CONCAT(email, '') AS email FROM big"); \
                ok("CREATE OR REPLACE VIEW dupt_scan AS SELECT id + 0 AS id, CONCAT(st, '') AS st FROM dupt"); \
                CHECK(num("SELECT id FROM big WHERE id = 60001") == 60001 && num("SELECT id FROM big WHERE email = 'k1@example.com'") == 60001 && \
                      num("SELECT id FROM big WHERE email = 'k2@example.com'") == 1500 && num("SELECT COUNT(*) FROM big WHERE email = 'User1500@Example.com'") == 0 && \
                      num("SELECT COUNT(*) FROM big WHERE id = 1501") == 0 && num("SELECT LENGTH(pad) FROM big WHERE id = 2500") == 300 && \
                      num("SELECT id FROM big WHERE email = 'User2500@Example.com'") == 2500, "%s: committed writes through the indexes", what); \
                CHECK(num("SELECT COUNT(*) FROM big WHERE id IN (60002, 60003)") == 0 && num("SELECT id FROM big WHERE id = 1503") == 1503 && \
                      num("SELECT id FROM big WHERE email = 'User1504@Example.com'") == 1504 && num("SELECT COUNT(*) FROM big WHERE email IN ('k3@example.com', 'k4@example.com', 'k5@example.com')") == 0 && \
                      num("SELECT id FROM big WHERE id = 1505") == 1505, "%s: rolled-back and unfinished writes absent", what); \
                CHECK(SAMEK("big", "id BETWEEN 1490 AND 1510") && SAMEK("big", "email = 'k2@example.com'") && SAMEK("big", "id = 2500") && \
                      SAMEK("dupt", "st = 'gone'") && SAMEK("dupt", "id = 10") && SAMEK("dupt", "st = 'draft'") && \
                      num("SELECT COUNT(*) FROM big") == num("SELECT COUNT(*) FROM big_scan"), "%s: indexes agree with a full read", what); \
                CHECK(num("SELECT COUNT(*) FROM ai") == 1 && num("SELECT id FROM ai WHERE v = 7") == 1, "%s: table dropped and created again", what); \
            } while (0)
            KILL_CHECKS("after kill -9");
            CHECK(ok("INSERT INTO big (id, email, pad) VALUES (60004, 'k6@example.com', 'p')") &&
                  err_has("INSERT INTO big (id, email, pad) VALUES (60005, 'k2@example.com', 'p')", "uplicate"), "writes after the recovery keep uniqueness");
            db_shutdown();
            CHECK(db_init(TK), "reopen after the recovered trees are merged");
            ok("USE d");
            CHECK(num("SELECT id FROM big WHERE email = 'k6@example.com'") == 60004 && stat_num("in_memory_indexes") == 0, "trees merged at shutdown");
            KILL_CHECKS("after the merge");
            db_shutdown();
            // caduta di corrente a ogni scrittura del recupero stesso: il recupero dopo ha lo stesso risultato
            int points = 0, rdone = 0, bad = 0;
            for (int k = 1; k < 400 && !rdone && bad < 3; k++) {
                sh("rm -rf " TK " && cp -r " TK2 " " TK);
                remove(POWER_JOURNAL);
                pid_t pp = fork();
                if (pp == 0) {
                    g_power = true;
                    g_power_at = k;
                    bool up = db_init(TK);
                    g_power = false;
                    _exit(up ? 3 : 5);
                }
                int ps;
                waitpid(pp, &ps, 0);
                if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) rdone = 1;
                power_restore();
                if (!db_init(TK)) { CHECK(false, "restart after a power cut in the recovery at write %d: %s", k, db_init_error()); bad++; continue; }
                ok("USE d");
                int f0 = g_fail;
                KILL_CHECKS("power cut in the recovery");
                if (g_fail != f0) { printf("  (at write %d)\n", k); bad++; }
                db_shutdown();
                points++;
            }
            CHECK(rdone, "the recovery eventually completes without a power cut");
            printf("on-disk index: power cut in the recovery after kill -9, %d points checked\n", points);
            sh("rm -rf " TK " " TK2);
            #undef KILL_CHECKS
            #undef SAMEK
            #undef TK2
            #undef TK
        }
        // P1.15: coda della catena dal catalogo. Dopo un riavvio la prima scrittura parte dall'ultima pagina nota; la
        // mappa dello spazio libero si completa un po' alla volta, poi lo spazio dei DELETE torna utilizzabile
        {
            #define TT BASE "_tail"
            sh("rm -rf " TT " && mkdir -p " TT);
            CHECK(db_init(TT), "init for the tail tests");
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE tl (id INT PRIMARY KEY, pad VARCHAR(300))");
            ok("BEGIN");
            for (int i = 1; i <= 6000; i++) { char q3[400]; snprintf(q3, sizeof(q3), "INSERT INTO tl VALUES (%d, '%0280d')", i, i); ok(q3); }
            ok("COMMIT");
            ok("DELETE FROM tl WHERE id <= 3000");                   // metà delle pagine con spazio libero
            long long pages0 = num("SELECT data_length FROM information_schema.tables WHERE table_name = 'tl'");
            db_shutdown();
            CHECK(db_init(TT), "reopen with the tail in the catalog");
            ok("USE d");
            long long t0 = stat_num("buffer_misses");
            CHECK(ok("INSERT INTO tl VALUES (100000, 'x')"), "first insert after restart");
            long long t1 = stat_num("buffer_misses");
            CHECK(t1 - t0 < 60, "the first insert after a restart read %lld pages (table ~500)", t1 - t0);
            ok("BEGIN");
            for (int i = 1; i <= 3000; i++) { char q3[400]; snprintf(q3, sizeof(q3), "INSERT INTO tl VALUES (%d, '%0280d')", 200000 + i, i); ok(q3); }
            ok("COMMIT");
            long long pages1 = num("SELECT data_length FROM information_schema.tables WHERE table_name = 'tl'");
            CHECK(num("SELECT COUNT(*) FROM tl") == 6001 && num("SELECT id FROM tl WHERE id = 203000") == 203000 && num("SELECT id FROM tl WHERE id = 100000") == 100000,
                  "rows inserted after the restart are all there");
            CHECK(pages0 > 0 && pages1 <= pages0 + pages0 / 4, "deleted space reused once the free-space map completes: %lld -> %lld bytes", pages0, pages1);
            // TRUNCATE: radice nuova, la coda salvata non vale più
            db_shutdown();
            CHECK(db_init(TT), "reopen before TRUNCATE");
            ok("USE d");
            CHECK(ok("TRUNCATE TABLE tl") && ok("INSERT INTO tl VALUES (1, 'a'), (2, 'b')"), "truncate and insert");
            db_shutdown();
            CHECK(db_init(TT), "reopen after TRUNCATE");
            ok("USE d");
            CHECK(ok("INSERT INTO tl VALUES (3, 'c')") && num("SELECT COUNT(*) FROM tl") == 3 && num("SELECT id FROM tl WHERE id = 2") == 2,
                  "inserts after TRUNCATE + restart use the new chain");
            // pagine aggiunte e arresto senza chiusura: la coda del catalogo è vecchia (si segue la catena)
            db_shutdown();
            pid_t tp = fork();
            if (tp == 0) {
                if (!db_init(TT)) _exit(2);
                ok("USE d");
                for (int i = 10; i < 400; i++) { char q3[400]; snprintf(q3, sizeof(q3), "INSERT INTO tl VALUES (%d, '%0280d')", i, i); ok(q3); }
                _exit(0);                                          // niente db_shutdown: il catalogo ha la coda di prima
            }
            int tst = 0;
            waitpid(tp, &tst, 0);
            CHECK(db_init(TT), "recovery after appends without shutdown");
            ok("USE d");
            CHECK(ok("INSERT INTO tl VALUES (5000, 'z')") && num("SELECT COUNT(*) FROM tl") == 394 && num("SELECT id FROM tl WHERE id = 399") == 399 &&
                  num("SELECT id FROM tl WHERE id = 5000") == 5000, "insert after recovery with a stale tail: %lld rows", num("SELECT COUNT(*) FROM tl"));
            db_shutdown();
            CHECK(db_init(TT), "reopen once more");
            ok("USE d");
            CHECK(num("SELECT COUNT(*) FROM tl") == 394, "nothing lost or duplicated across the restarts");
            // chiave di 16 colonne (P3.12): il catalogo v8 scrive solo le colonne usate e le rilegge tutte
            {
                char q4[1200];
                int k4 = snprintf(q4, sizeof(q4), "CREATE TABLE k16 (");
                for (int i = 0; i < 16; i++) k4 += snprintf(q4 + k4, sizeof(q4) - (size_t)k4, "%sc%d INT", i ? ", " : "", i);
                k4 += snprintf(q4 + k4, sizeof(q4) - (size_t)k4, ", UNIQUE KEY u16 (c0");
                for (int i = 1; i < 16; i++) k4 += snprintf(q4 + k4, sizeof(q4) - (size_t)k4, ", c%d", i);
                snprintf(q4 + k4, sizeof(q4) - (size_t)k4, "))");
                CHECK(ok(q4) && ok("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)"), "16-column unique key created");
                db_shutdown();
                CHECK(db_init(TT), "reopen with a 16-column key in the catalog");
                ok("USE d");
                QueryResult* dr = q("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)");
                CHECK(dr && !dr->success && strstr(dr->error, "uplicate"), "16-column key still enforced after restart: %s", dr ? dr->error : "null");
                db_result_free(dr);
                CHECK(ok("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,17)") &&
                      num("SELECT COUNT(DISTINCT seq_in_index) FROM information_schema.statistics WHERE table_name = 'k16'") == 16,
                      "all 16 key columns read back");
            }
            db_shutdown();
            #undef TT
            CHECK(db_init(TB), "back to the tree tests");
            ok("USE d");
            db_shutdown();
        }
        // pagina della radice danneggiata: si ripiega sulla lettura della tabella
        CHECK(db_init(TB), "reopen to damage a tree page");
        ok("USE d");
        CHECK(num("SELECT id FROM big WHERE id = 123") == 123, "lookup before the damage");
        db_shutdown();
        {
            QueryResult* dummy = NULL; (void)dummy;
            // la radice dell'albero di id: dal catalogo (EXPLAIN non la dice) — si danneggiano tutte le pagine d'indice
            int fd = open(TB "/segvault.db", O_RDWR);
            struct stat stt;
            fstat(fd, &stt);
            int damaged = 0;
            for (off_t off = 4096; off + 4096 <= stt.st_size; off += 4096) {
                unsigned char hdr[10];
                if (pread(fd, hdr, sizeof(hdr), off) != (ssize_t)sizeof(hdr)) break;
                uint16_t flags = (uint16_t)(hdr[8] | hdr[9] << 8);
                if ((flags & 0x20) && !(flags & 0x10)) { unsigned char junk[16]; memset(junk, 0x77, sizeof(junk)); if (pwrite(fd, junk, sizeof(junk), off + 200)) {} damaged++; }
            }
            close(fd);
            CHECK(damaged > 0, "index pages found on disk (%d)", damaged);
        }
        CHECK(db_init(TB), "reopen with damaged index pages");
        ok("USE d");
        CHECK(num("SELECT id FROM big WHERE id = 456") == 456 && num("SELECT id FROM big WHERE email = 'User888@Example.com'") == 888,
              "a damaged tree falls back to the table");
        // caduta di corrente a ogni scrittura di un CHECKPOINT che scrive gli alberi: dopo il ripristino le ricerche
        // sono giuste (albero intero e nominato dal catalogo, o nessun albero) e VACUUM recupera le pagine orfane
        db_shutdown();
        sh("rm -rf " TB "_pw && mkdir -p " TB "_pw");
        if (db_init(TB "_pw")) {
            ok("CREATE DATABASE d"); ok("USE d");
            ok("CREATE TABLE tp (id INT PRIMARY KEY, v VARCHAR(20))");
            ok("BEGIN");
            for (int i = 1; i <= 3000; i++) { char q2[100]; snprintf(q2, sizeof(q2), "INSERT INTO tp VALUES (%d, 'v%d')", i, i); ok(q2); }
            ok("COMMIT");
            ok("CHECKPOINT");                                   // nessun indice in memoria ancora: niente alberi
            db_shutdown();
        }
        int pw_points = 0, pw_bad = 0, pw_done = 0;
        for (int k = 1; k < 400 && !pw_done; k++) {
            sh("rm -rf " TB "_pwk && cp -r " TB "_pw " TB "_pwk");
            remove(POWER_JOURNAL);
            pid_t pp = fork();
            if (pp == 0) {
                if (!db_init(TB "_pwk")) _exit(2);
                ok("USE d");
                ok("SET GLOBAL synchronous = FULL");
                ok("UPDATE tp SET v = 'v1' WHERE id = 1");          // l'albero della chiusura non vale più
                if (num("SELECT v FROM tp WHERE id = 10") < 0) {}   // indice in memoria: il checkpoint lo riscrive
                g_power = true;
                g_power_at = k;
                ok("CHECKPOINT");
                g_power = false;
                _exit(3);
            }
            int ps;
            waitpid(pp, &ps, 0);
            if (WIFEXITED(ps) && WEXITSTATUS(ps) == 3) pw_done = 1;
            power_restore();
            if (!db_init(TB "_pwk")) { pw_bad++; CHECK(false, "restart after a power cut at write %d of the tree checkpoint: %s", k, db_init_error()); continue; }
            ok("USE d");
            bool good = true;
            for (int id = 1; id <= 3000 && good; id += 499) {
                char q2[100], want[16];
                snprintf(q2, sizeof(q2), "SELECT v FROM tp WHERE id = %d", id);
                snprintf(want, sizeof(want), "v%d", id);
                QueryResult* rr = q(q2);
                good = rr && rr->success && rr->num_rows == 1 && !strcmp(rr->rows[0].cells[0].value, want);
                db_result_free(rr);
            }
            QueryResult* vr2 = q("VACUUM");
            good = good && vr2 && vr2->success;
            db_result_free(vr2);
            if (!good) pw_bad++;
            CHECK(good, "power cut at write %d of the tree checkpoint: lookups right, VACUUM works", k);
            db_shutdown();
            pw_points++;
        }
        CHECK(pw_done, "the tree checkpoint eventually completes");
        printf("power cut while writing on-disk indexes: %d points checked, %d bad\n", pw_points, pw_bad);
        sh("rm -rf " TB "_pw " TB "_pwk");
        CHECK(db_init(TB), "reopen after the power-cut sweep");
        ok("USE d");
        // DROP TABLE e VACUUM: le pagine degli alberi tornano libere
        db_shutdown();
        CHECK(db_init(TB), "reopen for VACUUM");
        ok("USE d");
        ok("CREATE TABLE t2 (id INT PRIMARY KEY, v INT)");
        ok("BEGIN");
        for (int i = 1; i <= 5000; i++) { char q2[100]; snprintf(q2, sizeof(q2), "INSERT INTO t2 VALUES (%d, %d)", i, i); ok(q2); }
        ok("COMMIT");
        CHECK(num("SELECT v FROM t2 WHERE id = 4000") == 4000, "t2 indexed");
        CHECK(ok("CHECKPOINT"), "CHECKPOINT writes the trees");
        ok("DROP TABLE t2");
        QueryResult* vr = q("VACUUM");
        long long vfreed = vr && vr->success ? vr->rows_affected : -1;
        db_result_free(vr);
        CHECK(vfreed > 0, "VACUUM after DROP TABLE frees pages (%lld)", vfreed);
        CHECK(num("SELECT id FROM big WHERE id = 20000") == 20000 && num("SELECT COUNT(*) FROM big") == 19999 + 1 - 0, "big intact after VACUUM");
        db_shutdown();
        sh("rm -rf " TB);
        #undef TB
    }

    // ── 10b. P3.9: sequenze. Dopo una caduta NEXTVAL non ripete un valore già dato (riserva salvata con fsync);
    //         dopo una chiusura pulita prosegue esatto; un nome con spazi si rilegge ──
    {
        #define TQ BASE "_seq"
        sh("rm -rf " TQ " && mkdir -p " TQ);
        CHECK(db_init(TQ), "init for the sequence tests");
        ok("CREATE DATABASE d"); ok("USE d");
        ok("CREATE SEQUENCE s1");
        ok("CREATE SEQUENCE `my seq` START WITH 10");
        CHECK(num("SELECT NEXTVAL('my seq')") == 10, "sequence with a space in the name");
        long fs0 = g_fsyncs;
        for (int i = 1; i <= 100; i++) if (num("SELECT NEXTVAL('s1')") != i) { CHECK(false, "nextval %d", i); break; }
        CHECK(g_fsyncs - fs0 <= 8, "100 NEXTVAL calls: %ld fsyncs (reserve of 32)", g_fsyncs - fs0);
        db_shutdown();
        CHECK(db_init(TQ), "reopen after a clean shutdown");
        ok("USE d");
        CHECK(num("SELECT NEXTVAL('s1')") == 101 && num("SELECT NEXTVAL('my seq')") == 11, "after a clean shutdown the sequences continue exactly");
        db_shutdown();
        pid_t cp = fork();
        if (cp == 0) {
            if (!db_init(TQ)) _exit(2);
            ok("USE d");
            for (int i = 0; i < 50; i++) if (num("SELECT NEXTVAL('s1')") < 0) _exit(4);   // fino a 151
            _exit(0);                                           // caduta: niente chiusura
        }
        int cst;
        waitpid(cp, &cst, 0);
        CHECK(WIFEXITED(cst) && WEXITSTATUS(cst) == 0, "NEXTVAL before the crash");
        CHECK(db_init(TQ), "restart after a crash");
        ok("USE d");
        long long nv = num("SELECT NEXTVAL('s1')");
        CHECK(nv > 151, "after a crash NEXTVAL never repeats a value already given (%lld > 151)", nv);
        db_shutdown();
        sh("rm -rf " TQ);
        #undef TQ
    }

    // ── 11. P1.14: SELECT * a blocchi (db_execute_stream). In un processo nuovo il picco di memoria resta quello di
    //        un blocco; il risultato normale della stessa query vale tutta la tabella ──
    {
        #define TS BASE "_stream"
        sh("rm -rf " TS " && mkdir -p " TS);
        CHECK(db_init(TS), "init for the streaming test");
        ok("CREATE DATABASE d"); ok("USE d");
        ok("CREATE TABLE bigs (id INT, pad TEXT)");
        ok("INSERT INTO bigs VALUES (1, REPEAT('x', 1000))");
        for (int k = 0; k < 16; k++) { char q2[160]; snprintf(q2, sizeof(q2), "INSERT INTO bigs SELECT id + %d, pad FROM bigs", 1 << k); ok(q2); }
        db_shutdown();
        long peak_kb[3] = { -1, -1, -1 };
        for (int mode = 0; mode < 3; mode++) {
            int pfd[2];
            if (pipe(pfd) != 0) break;
            pid_t sp = fork();
            if (sp == 0) {
                close(pfd[0]);
                db_set_cache_size(16);
                long v[2] = { -1, -1 };
                if (db_init(TS)) {
                    ok("USE d");
                    long base = proc_status_kb("VmRSS:");
                    long rows = 0;
                    if (mode == 0) {
                        DbRowSink sk = { &rows, stream_begin, stream_rows };
                        QueryResult* sr = db_execute_stream("SELECT id, pad FROM bigs WHERE id > 0", &sk);
                        if (!sr || !sr->success || !sr->streamed || sr->streamed_rows != rows) rows = -1;
                        db_result_free(sr);
                    } else if (mode == 2) {                 // COUNT(*): contato durante la lettura
                        QueryResult* cr = db_execute("SELECT COUNT(*) FROM bigs WHERE pad <> 'y'");
                        rows = cr && cr->success && cr->num_rows == 1 ? atol(cr->rows[0].cells[0].value) : -1;
                        db_result_free(cr);
                    } else {
                        QueryResult* mr = db_execute("SELECT id, pad FROM bigs WHERE id > 0");
                        rows = mr && mr->success ? mr->num_rows : -1;
                        db_result_free(mr);
                    }
                    v[0] = rows;
                    v[1] = proc_status_kb("VmHWM:") - base;
                }
                if (write(pfd[1], v, sizeof(v)) < 0) {}
                _exit(0);
            }
            close(pfd[1]);
            long v[2] = { -1, -1 };
            if (read(pfd[0], v, sizeof(v)) != (ssize_t)sizeof(v)) v[0] = -1;
            close(pfd[0]);
            int st2;
            waitpid(sp, &st2, 0);
            CHECK(v[0] == 65536, "%s: every row (%ld)", mode == 0 ? "streamed" : mode == 1 ? "materialised" : "COUNT(*)", v[0]);
            peak_kb[mode] = v[1];
        }
        printf("SELECT of a 64 MB table: peak memory +%ld MB streamed, +%ld MB materialised\n", peak_kb[0] >> 10, peak_kb[1] >> 10);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        // ASan/TSan: quarantena e shadow memory (in TSan +39 MB streaming) trattengono la memoria liberata e gonfiano ogni misura (in CI +158 MB streaming, +300 MB
        // materializzata): la RSS misura l'allocatore, non il motore. Resta solo il confronto
        CHECK(peak_kb[0] >= 0 && peak_kb[0] < peak_kb[1], "streaming uses less memory than materialising (+%ld KB vs +%ld KB)", peak_kb[0], peak_kb[1]);
        CHECK(peak_kb[2] >= 0, "COUNT(*) with a filter (+%ld KB)", peak_kb[2]);
#else
        const long flat_kb = 32 * 1024;
        CHECK(peak_kb[0] >= 0 && peak_kb[0] < flat_kb && peak_kb[1] > 2 * peak_kb[0], "streaming keeps memory flat (+%ld KB vs +%ld KB)", peak_kb[0], peak_kb[1]);
        CHECK(peak_kb[2] >= 0 && peak_kb[2] < flat_kb, "COUNT(*) with a filter keeps memory flat (+%ld KB)", peak_kb[2]);
#endif
        printf("COUNT(*) of the same table: +%ld MB\n", peak_kb[2] >> 10);
        sh("rm -rf " TS);
        #undef TS
    }

    // ── 12. P1.14: ORDER BY senza LIMIT in streaming (ordinamento esterno): stesse righe, stesso ordine del
    //        risultato normale, anche con run minuscoli (molti file temporanei, più passate di fusione) ──
    {
        #define TO BASE "_sort"
        sh("rm -rf " TO " && mkdir -p " TO);
        CHECK(db_init(TO), "init for the external sort test");
        ok("CREATE DATABASE d"); ok("USE d");
        ok("CREATE TABLE s (id INT PRIMARY KEY, a INT, b TEXT, c DOUBLE)");
        ok("INSERT INTO s VALUES (1, 3, 'kiwi', 1.5), (2, NULL, 'apple', NULL), (3, 3, NULL, -2.25), (4, 1, 'pear', 0)");
        for (int k = 0; k < 11; k++) {
            char q2[200];
            snprintf(q2, sizeof(q2), "INSERT INTO s SELECT id + %d, (a * 7 + id) %% 13, CONCAT(b, id %% 5), c * 3 - id FROM s", 4 << k);
            ok(q2);
        }
        static const char* qs[] = {
            "SELECT * FROM s ORDER BY a",
            "SELECT id, a FROM s ORDER BY a DESC",
            "SELECT id FROM s ORDER BY a, b DESC",
            "SELECT b, id FROM s ORDER BY b NULLS FIRST, id",
            "SELECT b, id FROM s ORDER BY b DESC NULLS LAST, id DESC",
            "SELECT id, c FROM s ORDER BY c",
            "SELECT id, a + 1 AS x FROM s ORDER BY x, id",
            "SELECT id FROM s WHERE a = 5 ORDER BY b, id",
            "SELECT id FROM s WHERE a > 100 ORDER BY a",
            "SELECT id, b FROM s ORDER BY LENGTH(b), b, id",
        };
        static const size_t budgets[] = { 0, 4096, 64 };
        for (size_t bi = 0; bi < sizeof(budgets) / sizeof(budgets[0]); bi++) {
            xsort_set_budget(budgets[bi]);
            for (size_t qi = 0; qi < sizeof(qs) / sizeof(qs[0]); qi++) {
                QueryResult* mr = db_execute(qs[qi]);
                RowText want = { 0 }, got = { 0 };
                if (mr && mr->success) rt_add(&want, mr);
                DbRowSink sk = { &got, rt_begin, rt_rows };
                QueryResult* sr = db_execute_stream(qs[qi], &sk);
                bool same = mr && mr->success && sr && sr->success && sr->streamed && got.cols == mr->num_cols
                         && sr->streamed_rows == mr->num_rows && want.len == got.len
                         && (want.len == 0 || memcmp(want.buf, got.buf, want.len) == 0);
                CHECK(same, "streamed ORDER BY (budget %ld) matches the normal result: %s", (long)budgets[bi], qs[qi]);
                db_result_free(mr); db_result_free(sr);
                free(want.buf); free(got.buf);
            }
        }
        xsort_set_budget(0);
        // ── 13. P1.14: JOIN in streaming (sorgente 0 a blocchi, tabelle hash a destra tenute fra i blocchi): stesse
        //        righe, stesso ordine del join tutto insieme, anche con le righe mai unite di RIGHT / FULL in fondo ──
        ok("CREATE TABLE t (k INT, name TEXT)");
        ok("INSERT INTO t VALUES (0, 'zero'), (1, 'one'), (3, 'three'), (3, 'tre'), (7, 'seven'), (12, 'twelve'), "
           "(40, 'forty'), (NULL, 'none'), (99, 'ninetynine')");
        ok("CREATE TABLE u (name TEXT, tag TEXT)");
        ok("INSERT INTO u VALUES ('one', 'odd'), ('three', 'odd'), ('twelve', 'even'), ('nobody', 'x')");
        static const char* js[] = {
            "SELECT s.id, t.name FROM s JOIN t ON s.a = t.k",
            "SELECT s.id, t.name FROM s LEFT JOIN t ON s.a = t.k",
            "SELECT s.id, t.k, t.name FROM s RIGHT JOIN t ON s.a = t.k",
            "SELECT s.id, t.k FROM s FULL JOIN t ON s.a = t.k",
            "SELECT s.id, t.name, u.tag FROM s LEFT JOIN t ON s.a = t.k RIGHT JOIN u ON u.name = t.name",
            "SELECT s.id, t.name, u.tag FROM s JOIN t ON s.a = t.k JOIN u ON u.name = t.name WHERE s.id % 3 = 0",
            "SELECT s.id, t.k FROM s JOIN t ON s.a < t.k AND t.k < 4",
            "SELECT s.id, u.tag FROM s CROSS JOIN u WHERE s.id < 3000",
            "SELECT s.id, t.name FROM s LEFT JOIN t ON s.a = t.k ORDER BY t.name DESC, s.id",
            "SELECT s.id, t.k FROM s FULL JOIN t ON s.a = t.k ORDER BY t.k, s.id",
            "SELECT t.name, s.id FROM t JOIN s ON s.a = t.k",
            "SELECT s.id, t.name, u.tag FROM s JOIN t ON s.a = t.k LEFT JOIN u ON u.name = t.name",
            "SELECT s.id, u.tag, t.k FROM s CROSS JOIN u JOIN t ON t.k = s.a WHERE u.tag = 'odd'",
            "SELECT s.id, t.k, u.tag FROM s LEFT JOIN u ON u.name = 'one' FULL JOIN t ON s.a = t.k",
        };
        for (size_t qi = 0; qi < sizeof(js) / sizeof(js[0]); qi++) {
            QueryResult* mr = db_execute(js[qi]);
            RowText want = { 0 }, got = { 0 };
            if (mr && mr->success) rt_add(&want, mr);
            DbRowSink sk = { &got, rt_begin, rt_rows };
            QueryResult* sr = db_execute_stream(js[qi], &sk);
            bool same = mr && mr->success && mr->num_rows > 0 && sr && sr->success && sr->streamed &&
                        got.cols == mr->num_cols && sr->streamed_rows == mr->num_rows && want.len == got.len &&
                        (want.len == 0 || memcmp(want.buf, got.buf, want.len) == 0);
            CHECK(same, "streamed JOIN matches the normal result (%ld rows): %s", mr && mr->success ? (long)mr->num_rows : -1L, js[qi]);
            db_result_free(mr); db_result_free(sr);
            free(want.buf); free(got.buf);
        }
        // ── 13b. P6: join a passate per partizione (limite di memoria minuscolo): stesse righe del join normale, anche con
        //        chiavi NULL e le righe mai unite di LEFT / RIGHT / FULL; con tre tabelle si divide quella unita per chiave
        //        alla prima, ma non se un'altra è RIGHT / FULL (le sue righe mai unite uscirebbero a ogni passata); col CROSS
        //        JOIN il planner mette prima u filtrata e la chiave di s si lega a t, non alla prima: una passata sola ──
        executor_set_join_budget(1);
        for (size_t qi = 0; qi < sizeof(js) / sizeof(js[0]); qi++) {
            QueryResult* mr = db_execute(js[qi]);
            RowText want = { 0 }, got = { 0 };
            if (mr && mr->success) rt_add(&want, mr);
            DbRowSink sk = { &got, rt_begin, rt_rows };
            QueryResult* sr = db_execute_stream(js[qi], &sk);
            int passes = executor_join_passes();
            rt_sort(&want); rt_sort(&got);
            bool two = strstr(js[qi], "<") == NULL && strstr(js[qi], "RIGHT JOIN u") == NULL &&
                       strstr(js[qi], "CROSS JOIN u") == NULL;
            bool same = mr && mr->success && mr->num_rows > 0 && sr && sr->success && sr->streamed &&
                        sr->streamed_rows == mr->num_rows && want.len == got.len &&
                        memcmp(want.buf, got.buf, want.len) == 0 && (passes > 1) == two;
            CHECK(same, "JOIN in %d passes matches the normal result: %s", passes, js[qi]);
            db_result_free(mr); db_result_free(sr);
            free(want.buf); free(got.buf);
        }
        executor_set_join_budget(0);
        // ── 13c. P10: GROUP BY su un join a blocchi e a passate (gruppi tenuti fra le passate): stesse righe del GROUP BY
        //        normale, verso il client e da una tabella derivata, anche con LEFT JOIN, HAVING, ORDER BY, LIMIT ──
        static const char* gs[] = {
            "SELECT t.name, COUNT(*), SUM(s.a), MIN(s.b), MAX(s.b) FROM s JOIN t ON s.a = t.k GROUP BY t.name",
            "SELECT t.k, COUNT(s.id), MAX(s.b) FROM s LEFT JOIN t ON s.a = t.k GROUP BY t.k HAVING COUNT(s.id) > 1 ORDER BY t.k DESC LIMIT 5",
            "SELECT s.a % 3 AS g, t.name, AVG(s.id) FROM s JOIN t ON s.a = t.k GROUP BY g, t.name ORDER BY g, t.name",
            "SELECT COUNT(*), SUM(s.id) FROM s JOIN t ON s.a = t.k",
            "SELECT COUNT(*), MAX(t.name) FROM s JOIN t ON s.a = t.k WHERE s.id < 0",
            "SELECT DISTINCT t.name, s.id % 3 FROM s JOIN t ON s.a = t.k",                         // P10: DISTINCT fra i blocchi
            "SELECT DISTINCT s.a % 5 AS m, t.k FROM s LEFT JOIN t ON s.a = t.k ORDER BY m, t.k",
            "SELECT DISTINCT s.b FROM s JOIN t ON s.a = t.k WHERE s.b IS NOT NULL",
            // P10: statistici, bit a bit e booleani nel pozzo del join (ROUND: l'ordine delle righe cambia l'ultima cifra)
            "SELECT t.name, ROUND(STDDEV(s.id), 6), BIT_OR(s.id), BIT_AND(s.id), BIT_XOR(s.a), BOOL_AND(s.id > 0), ROUND(VAR_SAMP(s.a), 6) FROM s JOIN t ON s.a = t.k GROUP BY t.name",
            "SELECT t.k, ROUND(VARIANCE(DISTINCT s.a), 6), BIT_XOR(DISTINCT s.id % 4), BOOL_OR(s.b IS NULL) FROM s LEFT JOIN t ON s.a = t.k GROUP BY t.k",
            "SELECT t.name, JSON_LENGTH(JSON_ARRAYAGG(s.b)), JSON_LENGTH(JSON_OBJECTAGG(s.id, s.a)) FROM s JOIN t ON s.a = t.k GROUP BY t.name",
            // P10: tre tabelle (si divide t, unita per chiave alla prima; u si legge intera a ogni passata)
            "SELECT u.tag, COUNT(*), SUM(s.id), MAX(t.k) FROM s JOIN t ON s.a = t.k LEFT JOIN u ON u.name = t.name GROUP BY u.tag",
            "SELECT DISTINCT u.tag, s.a % 4 FROM s JOIN t ON s.a = t.k JOIN u ON u.name = t.name",
        };
        for (int bud = 0; bud < 2; bud++) {
            executor_set_join_budget(bud);
            for (size_t qi = 0; qi < sizeof(gs) / sizeof(gs[0]); qi++) {
                executor_set_join_budget(0);
                QueryResult* mr = db_execute(gs[qi]);
                executor_set_join_budget(bud);
                RowText want = { 0 }, got = { 0 }, der = { 0 };
                if (mr && mr->success) rt_add(&want, mr);
                DbRowSink sk = { &got, rt_begin, rt_rows };
                QueryResult* sr = db_execute_stream(gs[qi], &sk);
                int passes = executor_join_passes();
                char dq[512];
                snprintf(dq, sizeof(dq), "SELECT * FROM (%s) AS d", gs[qi]);
                QueryResult* dr = db_execute(dq);
                if (dr && dr->success) rt_add(&der, dr);
                rt_sort(&want); rt_sort(&got); rt_sort(&der);
                bool same = mr && mr->success && mr->num_rows > 0 && sr && sr->success && sr->streamed &&
                            sr->streamed_rows == mr->num_rows && want.len == got.len && memcmp(want.buf, got.buf, want.len) == 0 &&
                            dr && dr->success && der.len == want.len && memcmp(want.buf, der.buf, want.len) == 0 && (passes > 1) == (bud == 1 && !strstr(gs[qi], "< 0"));   // (nessuna riga: una passata)
                CHECK(same, "GROUP BY / DISTINCT over a JOIN streamed (%d passes) matches the normal result: %s (%s)", passes, gs[qi],
                      sr && !sr->success ? sr->error : dr && !dr->success ? dr->error : "differs");
                db_result_free(mr); db_result_free(sr); db_result_free(dr);
                free(want.buf); free(got.buf); free(der.buf);
            }
        }
        executor_set_join_budget(0);
        // ── 13d. P10: funzioni finestra su un join. Il join diretto si tiene tutto insieme; lo stesso join in una tabella
        //        derivata si legge a passate e la finestra fuori dà le stesse righe (la via indicata nel TODO) ──
        static const char* wj[][2] = {
            { "SELECT s.id, t.name, ROW_NUMBER() OVER (PARTITION BY t.name ORDER BY s.id) FROM s JOIN t ON s.a = t.k",
              "SELECT id, name, ROW_NUMBER() OVER (PARTITION BY name ORDER BY id) FROM (SELECT s.id, t.name FROM s JOIN t ON s.a = t.k) AS d" },
            { "SELECT s.id, t.k, SUM(s.a) OVER (PARTITION BY t.k), RANK() OVER (ORDER BY s.b) FROM s LEFT JOIN t ON s.a = t.k",
              "SELECT id, k, SUM(a) OVER (PARTITION BY k), RANK() OVER (ORDER BY b) FROM (SELECT s.id, t.k, s.a, s.b FROM s LEFT JOIN t ON s.a = t.k) AS d" },
        };
        for (size_t qi = 0; qi < sizeof(wj) / sizeof(wj[0]); qi++) {
            QueryResult* mr = db_execute(wj[qi][0]);
            executor_set_join_budget(1);
            QueryResult* dr = db_execute(wj[qi][1]);
            int passes = executor_join_passes();
            executor_set_join_budget(0);
            RowText want = { 0 }, der = { 0 };
            if (mr && mr->success) rt_add(&want, mr);
            if (dr && dr->success) rt_add(&der, dr);
            rt_sort(&want); rt_sort(&der);
            bool same = mr && mr->success && mr->num_rows > 0 && dr && dr->success && dr->num_rows == mr->num_rows &&
                        want.len == der.len && memcmp(want.buf, der.buf, want.len) == 0 && passes > 1;
            CHECK(same, "window over a JOIN in a derived table (%d passes) matches the direct one: %s (%s)", passes, wj[qi][1],
                  mr && !mr->success ? mr->error : dr && !dr->success ? dr->error : "differs");
            db_result_free(mr); db_result_free(dr);
            free(want.buf); free(der.buf);
        }
        // ── 14. P1.14: funzioni finestra con l'ordinamento esterno: con run minuscoli (file temporanei, più
        //        passate di fusione) stesso risultato dell'ordinamento in memoria, per ogni tipo di funzione ──
        static const char* ws[] = {
            "SELECT id, ROW_NUMBER() OVER (PARTITION BY a ORDER BY b DESC, id) FROM s ORDER BY id",
            "SELECT id, RANK() OVER (ORDER BY a), DENSE_RANK() OVER (PARTITION BY b ORDER BY a DESC) FROM s ORDER BY id",
            "SELECT id, ROW_NUMBER() OVER () FROM s WHERE id < 50 ORDER BY id",
            "SELECT id, SUM(a) OVER (PARTITION BY id % 7 ORDER BY a), COUNT(*) OVER (PARTITION BY a) FROM s ORDER BY id",
            "SELECT id, MIN(b) OVER (PARTITION BY a ORDER BY id), MAX(c) OVER (PARTITION BY a), AVG(a) OVER () FROM s ORDER BY id",
            "SELECT id, SUM(c) OVER (ORDER BY id ROWS BETWEEN 3 PRECEDING AND 2 FOLLOWING) FROM s ORDER BY id",
            "SELECT id, MAX(b) OVER (PARTITION BY a ORDER BY id ROWS BETWEEN 5 PRECEDING AND CURRENT ROW) FROM s ORDER BY id",
            "SELECT id, COUNT(c) OVER (ORDER BY a RANGE BETWEEN 2 PRECEDING AND 1 FOLLOWING) FROM s ORDER BY id",
            "SELECT id, COUNT(*) OVER (ORDER BY id ROWS 4 PRECEDING), COUNT(*) OVER (PARTITION BY a ORDER BY id ROWS BETWEEN 1 PRECEDING AND 2 FOLLOWING) FROM s ORDER BY id",
            "SELECT id, LAG(b, 2, 'none') OVER (PARTITION BY a ORDER BY id), LEAD(c) OVER (ORDER BY c, id) FROM s ORDER BY id",
            "SELECT id, FIRST_VALUE(b) OVER (PARTITION BY a ORDER BY c DESC, id), LAST_VALUE(id) OVER (PARTITION BY a) FROM s ORDER BY id",
            "SELECT id, NTILE(4) OVER (PARTITION BY a ORDER BY id), NTH_VALUE(b, 3) OVER (PARTITION BY a ORDER BY id) FROM s ORDER BY id",
            "SELECT id, PERCENT_RANK() OVER (PARTITION BY a ORDER BY c), CUME_DIST() OVER (ORDER BY b) FROM s ORDER BY id",
            "SELECT a, COUNT(*) FROM (SELECT a, ROW_NUMBER() OVER (PARTITION BY a ORDER BY id DESC) AS rn FROM s) AS t WHERE rn <= 3 GROUP BY a ORDER BY a",
        };
        static const size_t wbudgets[] = { 64, 4096 };
        for (size_t qi = 0; qi < sizeof(ws) / sizeof(ws[0]); qi++) {
            xsort_set_budget(0);
            QueryResult* mr = db_execute(ws[qi]);
            RowText want = { 0 };
            if (mr && mr->success) rt_add(&want, mr);
            for (size_t bi = 0; bi < sizeof(wbudgets) / sizeof(wbudgets[0]); bi++) {
                xsort_set_budget(wbudgets[bi]);
                QueryResult* sr = db_execute(ws[qi]);
                RowText got = { 0 };
                if (sr && sr->success) rt_add(&got, sr);
                bool same = mr && mr->success && mr->num_rows > 0 && sr && sr->success && sr->num_rows == mr->num_rows
                         && want.len == got.len && memcmp(want.buf, got.buf, want.len) == 0;
                CHECK(same, "window with sort runs of %ld bytes matches the in-memory sort: %s (%s)", (long)wbudgets[bi], ws[qi],
                      sr && !sr->success ? sr->error : mr && !mr->success ? mr->error : "differs");
                db_result_free(sr);
                free(got.buf);
            }
            db_result_free(mr);
            free(want.buf);
        }
        xsort_set_budget(64);
        // il primo di ogni partizione è uno per valore distinto; COUNT(*) OVER (PARTITION BY) è la dimensione del gruppo
        CHECK(num("SELECT COUNT(*) FROM (SELECT ROW_NUMBER() OVER (PARTITION BY a ORDER BY id) AS rn FROM s) AS t WHERE rn = 1")
              == num("SELECT COUNT(*) FROM (SELECT DISTINCT a FROM s) AS x"), "ROW_NUMBER restarts in every partition (spilled sort)");
        CHECK(num("SELECT SUM(n) FROM (SELECT DISTINCT a, COUNT(*) OVER (PARTITION BY a) AS n FROM s) AS t") == num("SELECT COUNT(*) FROM s"),
              "COUNT(*) OVER (PARTITION BY) sums to the table size (spilled sort)");
        CHECK(num("SELECT MAX(rn) FROM (SELECT ROW_NUMBER() OVER (ORDER BY b) AS rn FROM s) AS t") == num("SELECT COUNT(*) FROM s"),
              "ROW_NUMBER over the whole table reaches the row count (spilled sort)");
        CHECK(err_has("SELECT id, NTILE(0) OVER (ORDER BY id) FROM s", "NTILE needs a positive number of groups"), "NTILE(0) is an error");
        CHECK(err_has("SELECT id, NTH_VALUE(b, 0) OVER (ORDER BY id) FROM s", "NTH_VALUE needs a positive row number"), "NTH_VALUE(x, 0) is an error");
        xsort_set_budget(0);
        db_shutdown();
        sh("rm -rf " TO);
        #undef TO
    }

    sh("rm -rf " BASE " " WORK " " CRASH);
    if (g_fail) { printf("durability tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d durability checks passed\n", g_tests, g_tests);
    return 0;
}
