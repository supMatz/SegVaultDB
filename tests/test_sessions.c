// Sessioni: stato separato (database, utente, transazione, savepoint) e un solo proprietario delle transazioni.
#include "src/bridge/db_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include "harness.h"



static bool ok(const char* sql) { QueryResult* r = db_execute(sql); bool g = r && r->success; db_result_free(r); return g; }
static long long num(const char* sql) {
    QueryResult* r = db_execute(sql);
    long long v = r && r->success && r->num_rows ? atoll(r->rows[0].cells[0].value) : -1;
    db_result_free(r);
    return v;
}
static bool text(const char* sql, char* out, size_t n) {
    QueryResult* r = db_execute(sql);
    bool g = r && r->success && r->num_rows && r->rows[0].cells[0].value;
    snprintf(out, n, "%.*s", (int)n - 1, g ? r->rows[0].cells[0].value : r && !r->success ? r->error : "?");
    db_result_free(r);
    return g;
}
static const char* cur(void) { const char* c = db_current_database(); return c ? c : ""; }

static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }

// statement con il flag di annullamento del thread (Cancel della GUI, KILL QUERY): ferma anche l'attesa di un lock
typedef struct { const char* sql; atomic_int cancel; bool ok; char err[300]; double ms; } CancelArg;
static void* cancel_thread(void* p) {
    CancelArg* a = p;
    db_set_thread_cancel(&a->cancel);
    double t0 = now_ms();
    QueryResult* r = db_execute(a->sql);
    a->ms = now_ms() - t0;
    a->ok = r && r->success;
    snprintf(a->err, sizeof(a->err), "%.290s", r && !r->success ? r->error : "");
    db_result_free(r);
    db_set_thread_cancel(NULL);
    return NULL;
}

// lettori sovrapposti (P1.7): BEGIN; SELECT ... FOR SHARE; pausa; COMMIT in ciclo finché stop
typedef struct { DbSession* s; atomic_int* stop; int rounds; } RdArg;
static void enter_wait(DbSession* s) {
    for (;;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter(s)) return;
        db_session_wait(seq, 50);
    }
}
static void* reader_thread(void* p) {
    RdArg* a = p;
    while (!atomic_load(a->stop)) {
        enter_wait(a->s);
        QueryResult* r = db_execute("BEGIN");
        db_result_free(r);
        r = db_execute("SELECT COUNT(*) FROM a.t FOR SHARE");
        db_result_free(r);
        db_session_leave(a->s);
        usleep(15 * 1000);                           // tiene il lock S mentre gli altri entrano
        enter_wait(a->s);
        r = db_execute("COMMIT");
        db_result_free(r);
        db_session_leave(a->s);
        a->rounds++;
        usleep(2 * 1000);
    }
    return NULL;
}

// uno statement di una sessione in un thread (deadlock)
typedef struct { DbSession* s; const char* sql; bool ok; char err[300]; } DlArg;
static void* dl_thread(void* p) {
    DlArg* a = p;
    while (!db_session_enter(a->s)) usleep(1000);
    QueryResult* r = db_execute(a->sql);
    a->ok = r && r->success;
    snprintf(a->err, sizeof(a->err), "%.290s", r && !r->success ? r->error : "");
    db_result_free(r);
    db_session_leave(a->s);
    return NULL;
}

// CR-A5: un thread usa il nome di db_current_database() mentre un altro crea ed elimina database (sotto
// make test-tsan: prima il nome era un puntatore nel catalogo, riallocato e compattato dal DDL)
static atomic_int g_cd_stop;
static void* cd_reader(void* a) {
    (void)a;
    unsigned long sum = 0;
    while (!atomic_load(&g_cd_stop)) {
        const char* db = db_current_database();
        for (int k = 0; k < 50 && db; k++) sum += strlen(db);
    }
    return (void*)(uintptr_t)sum;
}
static void* cd_ddl(void* a) {
    (void)a;
    for (int i = 0; i < 120; i++) {
        char q[64];
        snprintf(q, sizeof q, "DROP DATABASE IF EXISTS cd%d", i); db_result_free(db_execute(q));
        snprintf(q, sizeof q, "CREATE DATABASE cd%d", i + 1000); db_result_free(db_execute(q));
    }
    atomic_store(&g_cd_stop, 1);
    return NULL;
}

// AUD-8: SELECT GET_LOCK(nome, secondi) in un'altra sessione, su un altro thread (aspetta fuori dal motore)
typedef struct { DbSession* s; const char* sql; long long v; double ms; } GlArg;
static void* gl_thread(void* p) {
    GlArg* a = p;
    double t0 = now_ms();
    if (db_session_enter(a->s)) { a->v = num(a->sql); db_session_leave(a->s); }
    a->ms = now_ms() - t0;
    return NULL;
}

// AUD-6: una sessione ripresa da un altro thread ritrova il suo LAST_INSERT_ID()
typedef struct { DbSession* s; long long v; } LiArg;
static void* li_thread(void* p) {
    LiArg* a = p;
    if (db_session_enter(a->s)) { a->v = num("SELECT LAST_INSERT_ID()"); db_session_leave(a->s); }
    return NULL;
}

// ── P1.18: lock per riga ──
// una transazione di trasferimento: due conti, importo, COMMIT o ROLLBACK; deadlock / attesa scaduta = riprova
typedef struct { int tid, rounds, commits, rollbacks, deadlocks, errors; atomic_int* stop; char err[200]; } XferArg;
static bool sx(const char* sql, char* err, size_t en) {
    QueryResult* r = db_execute(sql);
    bool g = r && r->success;
    if (!g && err && !err[0]) snprintf(err, en, "%.150s | %.40s", r ? r->error : "null", sql);
    db_result_free(r);
    return g;
}
static void* xfer_thread(void* p) {
    XferArg* a = p;
    DbSession* s = db_session_new();
    unsigned seed = 12345u + (unsigned)a->tid * 7919u;
    enter_wait(s);
    sx("USE a", NULL, 0);
    db_session_leave(s);
    while (!atomic_load(a->stop)) {
        int x = (int)(rand_r(&seed) % 40) + 1, y = (int)(rand_r(&seed) % 40) + 1, amt = (int)(rand_r(&seed) % 50) + 1;
        if (x == y) continue;
        bool rb = rand_r(&seed) % 4 == 0;
        char q1[96], q2[96], e[200] = "";
        snprintf(q1, sizeof q1, "UPDATE acc SET bal = bal - %d WHERE id = %d", amt, x);
        snprintf(q2, sizeof q2, "UPDATE acc SET bal = bal + %d WHERE id = %d", amt, y);
        // ogni statement in un turno sul motore, come le richieste di connessioni diverse
        enter_wait(s); bool ok1 = sx("BEGIN", e, sizeof e) && sx(q1, e, sizeof e); db_session_leave(s);
        usleep(rand_r(&seed) % 500);
        bool ok2 = false;
        if (ok1) { enter_wait(s); ok2 = sx(q2, e, sizeof e); db_session_leave(s); }
        enter_wait(s);
        if (ok1 && ok2 && !rb) { if (sx("COMMIT", e, sizeof e)) a->commits++; else a->errors++; }
        else {
            if (db_session_in_transaction(s)) sx("ROLLBACK", NULL, 0);
            if (ok1 && ok2) a->rollbacks++;
            else if (strstr(e, "Deadlock") || strstr(e, "Lock wait")) a->deadlocks++;
            else { a->errors++; if (!a->err[0]) snprintf(a->err, sizeof a->err, "%s", e); }
        }
        db_session_leave(s);
        a->rounds++;
    }
    db_session_end(s);
    return NULL;
}
// P1.18: DELETE e INSERT di valori UNIQUE a caso con lock per riga, COMMIT e ROLLBACK a caso: un ROLLBACK che
// rimettesse un valore già confermato da un'altra transazione lascerebbe un duplicato (controllato alla fine)
static void* uq_thread(void* p) {
    XferArg* a = p;
    DbSession* s = db_session_new();
    unsigned seed = 777u + (unsigned)a->tid * 104729u;
    enter_wait(s); sx("USE a", NULL, 0); db_session_leave(s);
    while (!atomic_load(a->stop)) {
        int x = (int)(rand_r(&seed) % 60) + 1, y = (int)(rand_r(&seed) % 60) + 61, c = (int)(rand_r(&seed) % 25) + 1;
        bool rb = rand_r(&seed) % 3 == 0;
        char q1[96], q2[96], e[200] = "";
        snprintf(q1, sizeof q1, "DELETE FROM uqs WHERE id = %d", x);
        snprintf(q2, sizeof q2, "INSERT INTO uqs VALUES (%d, 'c%d')", rand_r(&seed) % 2 ? x : y, c);
        enter_wait(s); bool ok1 = sx("BEGIN", e, sizeof e) && sx(q1, e, sizeof e); db_session_leave(s);
        usleep(rand_r(&seed) % 300);
        bool ok2 = false;
        if (ok1) { enter_wait(s); ok2 = sx(q2, e, sizeof e); db_session_leave(s); }
        enter_wait(s);
        if (ok1 && ok2 && !rb) { if (sx("COMMIT", e, sizeof e)) a->commits++; else a->errors++; }
        else {
            if (db_session_in_transaction(s)) sx("ROLLBACK", NULL, 0);
            if (ok1 && ok2) a->rollbacks++;
            else if (strstr(e, "Deadlock") || strstr(e, "Lock wait") || strstr(e, "Duplicate") || strstr(e, "UNIQUE") || strstr(e, "unique")) a->deadlocks++;
            else { a->errors++; if (!a->err[0]) snprintf(a->err, sizeof a->err, "%s", e); }
        }
        db_session_leave(s);
        a->rounds++;
    }
    db_session_end(s);
    return NULL;
}
// legge la somma (versione confermata) finché stop: deve essere sempre la stessa
typedef struct { atomic_int* stop; long long expect; int reads, bad; long long seen; } SumArg;
static void* sum_thread(void* p) {
    SumArg* a = p;
    DbSession* s = db_session_new();
    enter_wait(s); sx("USE a", NULL, 0); db_session_leave(s);
    while (!atomic_load(a->stop)) {
        enter_wait(s);
        QueryResult* r = db_execute("SELECT SUM(bal), COUNT(*) FROM acc");
        if (r && r->success && r->num_rows == 1) {
            long long v = atoll(r->rows[0].cells[0].value), c = atoll(r->rows[0].cells[1].value);
            a->reads++;
            if (v != a->expect || c != 40) { a->bad++; a->seen = v; }
        }
        db_result_free(r);
        db_session_leave(s);
        usleep(200);
    }
    db_session_end(s);
    return NULL;
}

// versione confermata incrementale + ricerca per chiave con un indice in memoria: righe cancellate o con la chiave
// cambiata da una transazione aperta di un'altra sessione si leggono com'erano (prima: crash / righe perse)
static char* ro_text(const char* sql, const char* db) {
    bool refused = false;
    QueryResult* r = db_execute_readonly(sql, db, NULL, 0, &refused);
    static char buf[256];
    buf[0] = 0;
    if (refused) snprintf(buf, sizeof(buf), "refused");
    else if (!r || !r->success) snprintf(buf, sizeof(buf), "error %.200s", r ? r->error : "");
    else for (int i = 0; i < r->num_rows; i++) {
        size_t l = strlen(buf);
        snprintf(buf + l, sizeof(buf) - l, "%s%s", i ? ";" : "", r->rows[i].cells[0].value ? r->rows[i].cells[0].value : "NULL");
    }
    db_result_free(r);
    return buf;
}
static void snap_index_test(void) {
    CHECK(ok("CREATE DATABASE sk") && ok("USE sk") && ok("CREATE TABLE t (id INT PRIMARY KEY, k INT, v VARCHAR(10), KEY ik (k))") &&
          ok("INSERT INTO t SELECT x, x % 50, CONCAT('v', x) FROM GENERATE_SERIES(1, 2000) AS g(x)") &&
          num("SELECT COUNT(*) FROM t WHERE k = 7") == 40, "snapshot index table");
    DbSession* w = db_session_new();
    CHECK(db_session_enter(w) && ok("USE sk") && ok("BEGIN") && ok("DELETE FROM t WHERE id = 7") &&
          ok("UPDATE t SET k = 99 WHERE id = 57") && ok("UPDATE t SET k = 7 WHERE id = 8") && ok("INSERT INTO t VALUES (5000, 7, 'nuova')"),
          "open transaction changes keys");
    db_session_leave(w);
    CHECK(!strcmp(ro_text("SELECT COUNT(*) FROM t WHERE k = 7", "sk"), "40"), "index lookup sees the committed rows: %s",
          ro_text("SELECT COUNT(*) FROM t WHERE k = 7", "sk"));
    CHECK(!strcmp(ro_text("SELECT v FROM t WHERE k = 7 AND id IN (7, 57, 8, 5000) ORDER BY id", "sk"), "v7;v57"),
          "deleted and re-keyed rows as they were: %s", ro_text("SELECT v FROM t WHERE k = 7 AND id IN (7, 57, 8, 5000) ORDER BY id", "sk"));
    CHECK(!strcmp(ro_text("SELECT COUNT(*) FROM t WHERE k = 99", "sk"), "0"), "new key not visible yet");
    CHECK(!strcmp(ro_text("SELECT COUNT(*), SUM(id) FROM t", "sk"), "2000"), "scan sees the committed rows");
    CHECK(db_session_enter(w) && ok("COMMIT"), "commit");
    db_session_leave(w);
    db_session_end(w);
    CHECK(!strcmp(ro_text("SELECT COUNT(*) FROM t WHERE k = 7", "sk"), "40") && num("SELECT COUNT(*) FROM t WHERE k = 99") == 1,
          "after commit: the new version");
    // solo INSERT nella transazione aperta: nessuna riga confermata cambiata (prima: crash nella mappa delle chiavi vuota)
    DbSession* w2 = db_session_new();
    CHECK(db_session_enter(w2) && ok("USE sk") && ok("BEGIN") && ok("INSERT INTO t VALUES (6000, 7, 'solo')"), "insert-only transaction");
    db_session_leave(w2);
    CHECK(!strcmp(ro_text("SELECT COUNT(*) FROM t WHERE k = 7", "sk"), "40"), "key lookup with insert-only changes: %s",
          ro_text("SELECT COUNT(*) FROM t WHERE k = 7", "sk"));
    CHECK(db_session_enter(w2) && ok("ROLLBACK"), "rollback");
    db_session_leave(w2);
    db_session_end(w2);
}

// P1.17 fase 2, passo B: letture lunghe (scansioni) mentre uno scrittore cambia righe: ogni lettura vede lo stato di un
// commit (COUNT e SUM invarianti per transazione), le scritture non aspettano la fine delle scansioni, una DDL aspetta
static atomic_int g_lr_stop;
static atomic_long g_lr_reads, g_lr_bad, g_lr_err;
static void* lr_reader(void* a) {
    int kind = (int)(intptr_t)a;
    while (!atomic_load(&g_lr_stop)) {
        bool refused = false;
        QueryResult* r = db_execute_readonly(kind ? "SELECT COUNT(*) FROM lr" : "SELECT COUNT(*), SUM(v) FROM lr WHERE s LIKE 'r%'",
                                             "lrd", NULL, 0, &refused);
        if (refused || !r || !r->success) atomic_fetch_add(&g_lr_err, 1);
        else {
            long long c = atoll(r->rows[0].cells[0].value), sum = kind ? 400000 : atoll(r->rows[0].cells[1].value);
            if ((c != 40000 || sum != 400000) && atomic_fetch_add(&g_lr_bad, 1) < 3)
                fprintf(stderr, "long read %s: %lld rows, sum %lld\n", kind ? "COUNT(*)" : "SUM", c, sum);
            atomic_fetch_add(&g_lr_reads, 1);
        }
        db_result_free(r);
    }
    return NULL;
}
unsigned long long db_reader_yields(void);
unsigned long long db_reader_skips(int why);
static void long_read_test(void) {
    CHECK(ok("CREATE DATABASE lrd") && ok("USE lrd") && ok("CREATE TABLE lr (id INT PRIMARY KEY, v INT, s VARCHAR(400))") &&
          ok("INSERT INTO lr SELECT x, 10, CONCAT('riga ', x) FROM GENERATE_SERIES(1, 40000) AS g(x)"), "long read table");
    pthread_t th[3];
    int nrd = 3;
    for (int i = 0; i < nrd; i++) pthread_create(&th[i], NULL, lr_reader, (void*)(intptr_t)(i == 2));
    unsigned long long y0 = db_reader_yields();
    int nw = 0, failed = 0;
    unsigned seed = 7;
    double t0 = now_ms();
    char q[600];
    while (now_ms() - t0 < 1500) {
        int a = 1 + (int)(rand_r(&seed) % 40000), b = 1 + (int)(rand_r(&seed) % 40000), k = (int)(rand_r(&seed) % 4);
        if (a == b) continue;
        bool g = true;
        if (k == 0) {                                    // valore da una riga all'altra (SUM invariata al commit)
            snprintf(q, sizeof(q), "UPDATE lr SET v = v + 3 WHERE id = %d", a);
            char q2[100];
            snprintf(q2, sizeof(q2), "UPDATE lr SET v = v - 3 WHERE id = %d", b);
            g = ok("BEGIN") && ok(q) && ok(q2) && ok("COMMIT");
        } else if (k == 1) {                              // riga che cresce: si sposta di pagina
            snprintf(q, sizeof(q), "UPDATE lr SET s = CONCAT(s, REPEAT('r', 120)) WHERE id = %d AND LENGTH(s) < 300", a);
            g = ok(q);
        } else if (k == 2) {                              // cancellata e rinata in un altro posto, nella stessa transazione
            snprintf(q, sizeof(q), "INSERT INTO lr SELECT id + 100000, v, 'rinata' FROM lr WHERE id = %d", a);
            char q2[100], q3[100];
            snprintf(q2, sizeof(q2), "DELETE FROM lr WHERE id = %d", a);
            snprintf(q3, sizeof(q3), "UPDATE lr SET id = %d WHERE id = %d", a, a + 100000);
            g = ok("BEGIN") && ok(q) && ok(q2) && ok(q3) && ok("COMMIT");
        } else {                                          // annullata
            snprintf(q, sizeof(q), "DELETE FROM lr WHERE id = %d", a);
            g = ok("BEGIN") && ok(q) && ok("INSERT INTO lr VALUES (999999, 77, 'r')") && ok("ROLLBACK");
        }
        if (!g) { failed++; ok("ROLLBACK"); }
        nw++;
    }
    // una DDL durante le letture: aspetta le scansioni in corso, poi le letture riprendono
    bool ddl = ok("CREATE INDEX iv ON lr (v)") && ok("CREATE TABLE lr2 (x INT)") && ok("DROP TABLE lr2");
    usleep(30000);
    atomic_store(&g_lr_stop, 1);
    for (int i = 0; i < nrd; i++) pthread_join(th[i], NULL);
    CHECK(failed == 0 && nw > 100, "writes during long reads (%d, %d failed)", nw, failed);
    CHECK(atomic_load(&g_lr_bad) == 0 && atomic_load(&g_lr_err) == 0, "long reads always saw a committed state (%ld of %ld bad, %ld errors)",
          atomic_load(&g_lr_bad), atomic_load(&g_lr_reads), atomic_load(&g_lr_err));
    CHECK(db_reader_yields() > y0, "long reads gave the engine to writers (%llu times)", db_reader_yields() - y0);
    CHECK(ddl, "DDL waited for the long reads");
    CHECK(num("SELECT COUNT(*) FROM lr") == 40000 && num("SELECT SUM(v) FROM lr") == 400000, "final state: %lld rows, sum %lld", num("SELECT COUNT(*) FROM lr"), num("SELECT SUM(v) FROM lr"));
}

// P1.19: REPEATABLE READ come InnoDB. Le SELECT della transazione leggono la vista della prima (anche join e
// subquery), con le proprie modifiche; chi scrive non aspetta; ROLLBACK TO rimette la vista com'era; una DDL rinnova
static long long sn(DbSession* s, const char* sql) { enter_wait(s); long long v = num(sql); db_session_leave(s); return v; }
static bool sok(DbSession* s, const char* sql) { enter_wait(s); bool g = ok(sql); db_session_leave(s); return g; }
// lo statement aspetta un lock e scade (non fallisce per un altro motivo, per esempio un duplicato)
static bool swaits(DbSession* s, const char* sql) {
    enter_wait(s);
    QueryResult* r = db_execute(sql);
    db_session_leave(s);
    bool w = r && !r->success && strstr(r->error, "Lock wait timeout");
    if (!w) printf("  (%s -> %s)\n", sql, r ? (r->success ? "ok" : r->error) : "null");
    db_result_free(r);
    return w;
}
static void rr_test(void) {
    CHECK(ok("CREATE DATABASE rr") && ok("USE rr") && ok("CREATE TABLE t (id INT PRIMARY KEY, v INT, s VARCHAR(300))") &&
          ok("CREATE TABLE u (id INT PRIMARY KEY, tid INT, w INT)") &&
          ok("INSERT INTO t SELECT x, 10, CONCAT('r', x) FROM GENERATE_SERIES(1, 3000) AS g(x)") &&
          ok("INSERT INTO u SELECT x, x, 1 FROM GENERATE_SERIES(1, 3000) AS g(x)"), "RR tables");
    DbSession* a = db_session_new();
    DbSession* b = db_session_new();
    CHECK(sok(a, "USE rr") && sok(b, "USE rr") && sok(a, "SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ") &&
          sok(a, "BEGIN") && sn(a, "SELECT SUM(v) FROM t") == 30000, "RR view taken");
    // un'altra sessione cambia, sposta, cancella, inserisce e conferma: a vede sempre la sua vista
    CHECK(sok(b, "UPDATE t SET v = v + 1 WHERE id <= 100") && sok(b, "DELETE FROM t WHERE id BETWEEN 200 AND 209") &&
          sok(b, "INSERT INTO t VALUES (5000, 7, 'nuova')") &&
          sok(b, "UPDATE t SET s = REPEAT('x', 250) WHERE id BETWEEN 300 AND 320") &&
          sok(b, "BEGIN") && sok(b, "UPDATE u SET w = 5 WHERE id <= 50") && sok(b, "COMMIT"), "writers do not wait for the RR reader");
    CHECK(sn(a, "SELECT v FROM t WHERE id = 50 AND v > 0") == 10 && sn(b, "SELECT v FROM t WHERE id BETWEEN 50 AND 50") == 11 &&
          sn(a, "SELECT v FROM t WHERE id BETWEEN 50 AND 50") == 10 && sn(a, "SELECT v FROM t WHERE id BETWEEN 200 AND 200") == 10,
          "RR: plain column reads keep the view too");
    CHECK(sn(a, "SELECT SUM(v) FROM t") == 30000 && sn(a, "SELECT COUNT(*) FROM t") == 3000, "RR: same sum and count: %lld %lld",
          sn(a, "SELECT SUM(v) FROM t"), sn(a, "SELECT COUNT(*) FROM t"));
    CHECK(sn(a, "SELECT COUNT(*) FROM t WHERE id = 5000") == 0 && sn(a, "SELECT v FROM t WHERE id = 205") == 10 &&
          sn(a, "SELECT LENGTH(s) FROM t WHERE id = 310") == 4, "RR: key lookups in the view");
    CHECK(sn(a, "SELECT SUM(u.w) FROM t JOIN u ON u.tid = t.id") == 3000 &&
          sn(a, "SELECT SUM(w) FROM u WHERE tid IN (SELECT id FROM t WHERE v = 10)") == 3000, "RR: join and subquery in the view: %lld %lld",
          sn(a, "SELECT SUM(u.w) FROM t JOIN u ON u.tid = t.id"), sn(a, "SELECT SUM(w) FROM u WHERE tid IN (SELECT id FROM t WHERE v = 10)"));
    // le proprie modifiche si vedono: UPDATE sull'ultima versione (come InnoDB), INSERT, DELETE
    CHECK(sok(a, "UPDATE t SET v = v + 100 WHERE id = 1") && sn(a, "SELECT v FROM t WHERE id = 1") == 111,
          "RR: own UPDATE works on the latest version and is visible: %lld", sn(a, "SELECT v FROM t WHERE id = 1"));
    CHECK(sok(a, "INSERT INTO t VALUES (6000, 1000, 'mia')") && sok(a, "DELETE FROM t WHERE id = 2") &&
          sn(a, "SELECT COUNT(*) FROM t") == 3000 && sn(a, "SELECT SUM(v) FROM t") == 30000 + 101 + 1000 - 10,
          "RR: own INSERT and DELETE visible: %lld rows, sum %lld", sn(a, "SELECT COUNT(*) FROM t"), sn(a, "SELECT SUM(v) FROM t"));
    // ROLLBACK TO: la vista torna com'era prima delle modifiche annullate
    CHECK(sok(a, "SAVEPOINT p") && sok(a, "UPDATE t SET v = 0 WHERE id = 50") && sok(a, "DELETE FROM t WHERE id = 60") &&
          sn(a, "SELECT v FROM t WHERE id = 50") == 0 && sok(a, "ROLLBACK TO SAVEPOINT p") &&
          sn(a, "SELECT v FROM t WHERE id = 50") == 10 && sn(a, "SELECT v FROM t WHERE id = 60") == 10,
          "RR: ROLLBACK TO restores the view (50 = %lld, 60 = %lld)", sn(a, "SELECT v FROM t WHERE id = 50"), sn(a, "SELECT v FROM t WHERE id = 60"));
    // slot di una riga della vista cancellata da altri riusato da una riga propria: si vedono tutte e due
    CHECK(sok(b, "DELETE FROM t WHERE id = 3000") && sok(a, "INSERT INTO t VALUES (7000, 1, 'slot')") &&
          sn(a, "SELECT COUNT(*) FROM t WHERE id IN (3000, 7000)") == 2, "RR: own row next to a row deleted by others: %lld",
          sn(a, "SELECT COUNT(*) FROM t WHERE id IN (3000, 7000)"));
    CHECK(sok(a, "COMMIT") && sn(a, "SELECT COUNT(*) FROM t WHERE id IN (3000, 7000, 5000)") == 2, "RR: after COMMIT the latest version");
    // una DDL su una tabella usata dalla transazione aperta la aspetta (metadata lock, P1.22): la vista resta. Uno
    // statement non sicuro eseguito intanto (scrittura su una tabella con trigger) la rinnova: niente letture di
    // strutture cambiate sotto la vista
    CHECK(sok(b, "CREATE TABLE tg (x INT)") && sok(b, "CREATE TABLE tlog (x INT)") &&
          sok(b, "CREATE TRIGGER trg AFTER INSERT ON tg FOR EACH ROW INSERT INTO tlog VALUES (NEW.x)"), "trigger table");
    db_set_lock_wait_timeout(200);
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT COUNT(*) FROM t") == 2991 && !sok(b, "ALTER TABLE t ADD COLUMN q INT") &&
          sok(b, "INSERT INTO t VALUES (8000, 1, 'dopo')") && sn(a, "SELECT COUNT(*) FROM t WHERE id = 8000") == 0,
          "RR: a DDL on a table the transaction read waits for it, the view stays");
    CHECK(sok(b, "INSERT INTO tg VALUES (1)") && sn(a, "SELECT COUNT(*) FROM t WHERE id = 8000") == 1 && sok(a, "COMMIT"),
          "RR: view renewed after an unsafe statement");
    db_session_end(a);
    db_session_end(b);
}

// P1.18: lock per riga anche con chiavi primarie di più colonne (tabelle ponte, pivot di Laravel / WordPress)
static void composite_row_lock_test(void) {
    ok("CREATE DATABASE ck");
    ok("USE ck");
    ok("CREATE TABLE ol (ord INT, prod VARCHAR(20), qty INT, PRIMARY KEY (ord, prod))");
    ok("INSERT INTO ol VALUES (1, 'mela', 1), (1, 'pera', 1), (2, 'mela', 1), (2, 'pera', 1)");
    DbSession* a = db_session_new();
    DbSession* b = db_session_new();
    sok(a, "USE ck");
    sok(b, "USE ck");
    db_set_lock_wait_timeout(300);
    int r0 = db_row_lock_statements();
    CHECK(sok(a, "BEGIN") && sok(a, "UPDATE ol SET qty = 10 WHERE ord = 1 AND prod = 'mela'"), "A updates (1, mela)");
    double t0 = now_ms();
    CHECK(sok(b, "UPDATE ol SET qty = 20 WHERE prod = 'pera' AND ord = 1"), "B updates (1, pera) beside A (columns in the other order)");
    CHECK(now_ms() - t0 < 100 && db_row_lock_statements() - r0 >= 2, "no wait, row locks used (%d)", db_row_lock_statements() - r0);
    CHECK(sok(b, "DELETE FROM ol WHERE ord = 2 AND prod = 'pera'") && sok(b, "INSERT INTO ol VALUES (3, 'kiwi', 1)") &&
          sok(b, "UPDATE ol SET qty = qty + 1 WHERE (ord = 2 AND prod = 'mela') OR (ord = 3 AND prod = 'kiwi')"),
          "B deletes, inserts and updates two keys beside A");
    CHECK(!sok(b, "UPDATE ol SET qty = 99 WHERE ord = 1 AND prod = 'MELA '"), "the same row in another form waits (_ci, trailing spaces)");
    CHECK(!sok(b, "UPDATE ol SET qty = 99 WHERE ord = 1"), "half the key: the whole table, which waits for A");
    CHECK(!sok(b, "INSERT INTO ol VALUES (1, 'mela', 5)"), "a duplicate of A's row waits for A");
    CHECK(sok(a, "INSERT INTO ol VALUES (4, 'uva', 1)"), "A inserts (4, uva)");
    CHECK(!sok(b, "INSERT INTO ol VALUES (4, 'uva', 2)"), "B's insert of the same new key waits for A");
    CHECK(sok(a, "ROLLBACK"), "A rolls back");
    CHECK(sok(b, "INSERT INTO ol VALUES (4, 'uva', 2)") && sn(b, "SELECT qty FROM ol WHERE ord = 1 AND prod = 'mela'") == 1 &&
          sn(b, "SELECT qty FROM ol WHERE ord = 1 AND prod = 'pera'") == 20 && sn(b, "SELECT COUNT(*) FROM ol") == 5,
          "after A's rollback: B's rows kept, A's undone (%lld rows)", sn(b, "SELECT COUNT(*) FROM ol"));
    // FOR UPDATE per riga anche con la chiave composta; NOWAIT: un lock occupato è subito un errore (prima si aspettava)
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT qty FROM ol WHERE ord = 2 AND prod = 'mela' FOR UPDATE") == 2, "A locks (2, mela) FOR UPDATE");
    t0 = now_ms();
    CHECK(sok(b, "UPDATE ol SET qty = 7 WHERE ord = 1 AND prod = 'pera'") && now_ms() - t0 < 100, "B writes another row beside A's FOR UPDATE");
    db_set_lock_wait_timeout(2000);
    t0 = now_ms();
    QueryResult* nw = NULL;
    enter_wait(b);
    nw = db_execute("SELECT qty FROM ol WHERE ord = 2 AND prod = 'mela' FOR UPDATE NOWAIT");
    db_session_leave(b);
    double nw_ms = now_ms() - t0;
    CHECK(nw && !nw->success && strstr(nw->error, "NOWAIT is set") && nw_ms < 500, "NOWAIT on A's row fails at once (%.0f ms): %s", nw_ms, nw && nw->error ? nw->error : "");
    db_result_free(nw);
    CHECK(sn(b, "SELECT qty FROM ol WHERE ord = 1 AND prod = 'pera' FOR UPDATE NOWAIT") == 7, "NOWAIT on a free row works");
    CHECK(sok(a, "COMMIT"), "A commits");
    db_set_lock_wait_timeout(300);
    // coda di job (Laravel: SELECT ... WHERE reserved ... LIMIT 1 FOR UPDATE, poi UPDATE): il secondo worker aspetta il
    // primo e prende il job dopo. Prima FOR UPDATE senza chiave prendeva S sulla tabella: tutti e due leggevano il job 1
    // e all'UPDATE uno finiva in deadlock
    ok("CREATE TABLE jobs (id INT PRIMARY KEY, reserved INT)");
    ok("INSERT INTO jobs VALUES (1, 0), (2, 0), (3, 0)");
    db_set_lock_wait_timeout(5000);
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT id FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE") == 1, "worker A picks job 1");
    sok(b, "BEGIN");
    DlArg wb = { b, "SELECT id FROM ck.jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE", false, "" };
    pthread_t tq;
    pthread_create(&tq, NULL, dl_thread, &wb);
    usleep(150000);
    CHECK(!wb.ok && !wb.err[0], "worker B waits for A at the SELECT ... FOR UPDATE");
    CHECK(sok(a, "UPDATE jobs SET reserved = 1 WHERE id = 1") && sok(a, "COMMIT"), "A reserves job 1 and commits");
    pthread_join(tq, NULL);
    CHECK(wb.ok, "B's FOR UPDATE went through after A: %s", wb.err);
    CHECK(sn(b, "SELECT id FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE") == 2 && sok(b, "UPDATE jobs SET reserved = 1 WHERE id = 2") &&
          sok(b, "COMMIT"), "B gets job 2, no deadlock");
    CHECK(sn(a, "SELECT COUNT(*) FROM jobs WHERE reserved = 1") == 2, "two jobs reserved once each");
    // SKIP LOCKED: i worker non si aspettano, ognuno prende il primo job che nessun altro tiene
    ok("USE ck");
    ok("DELETE FROM jobs");
    ok("INSERT INTO jobs VALUES (1, 0), (2, 0), (3, 0), (4, 0), (5, 0)");
    DbSession* c = db_session_new();
    sok(c, "USE ck");
    db_set_lock_wait_timeout(2000);
    double ts0 = now_ms();
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT id FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED") == 1, "worker A gets job 1");
    CHECK(sok(b, "BEGIN") && sn(b, "SELECT id FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED") == 2, "worker B skips job 1 and gets job 2");
    CHECK(sok(c, "BEGIN") && sn(c, "SELECT * FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED") == 3, "worker C (SELECT *) gets job 3");
    CHECK(now_ms() - ts0 < 300, "nobody waited (%.0f ms)", now_ms() - ts0);
    CHECK(sok(a, "UPDATE jobs SET reserved = 1 WHERE id = 1") && sok(b, "UPDATE jobs SET reserved = 1 WHERE id = 2") &&
          sok(c, "UPDATE jobs SET reserved = 1 WHERE id = 3"), "each worker reserves its job beside the others");
    CHECK(sok(a, "COMMIT") && sok(b, "COMMIT") && sok(c, "COMMIT") && sn(a, "SELECT COUNT(*) FROM jobs WHERE reserved = 1") == 3,
          "three jobs reserved, each once");
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT id FROM jobs WHERE reserved = 0 ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED") == 4, "A gets job 4");
    QueryResult* sk = NULL;
    enter_wait(b);
    sk = db_execute("SELECT id FROM jobs ORDER BY id LIMIT 2 OFFSET 1 FOR UPDATE SKIP LOCKED");
    db_session_leave(b);
    CHECK(sk && sk->success && sk->num_rows == 2 && !strcmp(sk->rows[0].cells[0].value, "2") && !strcmp(sk->rows[1].cells[0].value, "3"),
          "LIMIT / OFFSET count only the rows not locked by others: %s", sk && sk->success ? (sk->num_rows ? sk->rows[0].cells[0].value : "none") : (sk ? sk->error : "null"));
    db_result_free(sk);
    CHECK(sok(a, "ROLLBACK"), "A rolls back");
    db_session_end(c);
    db_set_lock_wait_timeout(300);
    db_set_lock_wait_timeout(300);
    // un UNIQUE oltre la chiave: DELETE per righe, con un lock sui valori UNIQUE che toglie (preso dopo averli tolti):
    // chi reinserisce lo stesso valore aspetta, così la riga rimessa da un ROLLBACK non si scontra mai con una confermata
    ok("CREATE TABLE ou (a INT, b INT, code VARCHAR(10) UNIQUE, PRIMARY KEY (a, b))");
    ok("INSERT INTO ou VALUES (1, 1, 'x'), (1, 2, 'y')");
    r0 = db_row_lock_statements();
    CHECK(sok(a, "BEGIN") && sok(a, "DELETE FROM ou WHERE a = 1 AND b = 1"), "A deletes from a table with another UNIQUE");
    t0 = now_ms();
    CHECK(sok(b, "BEGIN") && sok(b, "DELETE FROM ou WHERE a = 1 AND b = 2") && now_ms() - t0 < 100 && db_row_lock_statements() - r0 >= 2,
          "B deletes another row beside A (row locks: %d)", db_row_lock_statements() - r0);
    CHECK(sok(b, "INSERT INTO ou VALUES (2, 2, 'y')"), "B reinserts the value it deleted itself");
    CHECK(sok(b, "INSERT INTO ou VALUES (2, 3, 'z')"), "B inserts a new value beside A");
    CHECK(swaits(b, "INSERT INTO ou VALUES (2, 1, 'x')"), "B's insert of the value A deleted waits for A");
    CHECK(swaits(b, "INSERT INTO ou VALUES (2, 1, 'X ')"), "the same value in another form waits too (_ci, trailing spaces)");
    CHECK(sok(a, "ROLLBACK"), "A rolls back: 'x' is back");
    QueryResult* dupx = NULL;
    enter_wait(b);
    dupx = db_execute("INSERT INTO ou VALUES (2, 1, 'x')");
    db_session_leave(b);
    CHECK(dupx && !dupx->success && !strstr(dupx->error, "Lock wait"), "after A's rollback B's 'x' is a duplicate: %s", dupx ? dupx->error : "null");
    db_result_free(dupx);
    CHECK(sok(b, "COMMIT") && sn(a, "SELECT COUNT(*) FROM ou") == 3 && sn(a, "SELECT COUNT(*) FROM ou WHERE code = 'x' AND a = 1") == 1,
          "B commits: (1,1,x), (2,2,y), (2,3,z)");
    CHECK(sok(a, "BEGIN") && sok(a, "DELETE FROM ou WHERE a = 1 AND b = 1") && sok(a, "COMMIT") && sok(b, "INSERT INTO ou VALUES (3, 1, 'x')"),
          "after A deletes 'x' and commits, B can insert it");
    // il caso comune "DELETE ...; INSERT ..." di due transazioni sulla stessa tabella (tabelle pivot con UNIQUE): nessuna
    // attesa e nessun deadlock se i valori sono diversi (un lock grossolano sui UNIQUE avrebbe dato 1213)
    t0 = now_ms();
    CHECK(sok(a, "BEGIN") && sok(b, "BEGIN") && sok(a, "DELETE FROM ou WHERE a = 2 AND b = 2") && sok(b, "DELETE FROM ou WHERE a = 2 AND b = 3") &&
          sok(a, "INSERT INTO ou VALUES (4, 1, 'y2')") && sok(b, "INSERT INTO ou VALUES (4, 2, 'z2')") && sok(a, "COMMIT") && sok(b, "COMMIT") &&
          now_ms() - t0 < 200, "DELETE + INSERT in two transactions side by side (%.0f ms)", now_ms() - t0);
    // due INSERT dello stesso valore UNIQUE: il secondo aspetta l'esito del primo (prima: subito "duplicato" anche se
    // poi il primo veniva annullato)
    CHECK(sok(a, "BEGIN") && sok(a, "INSERT INTO ou VALUES (7, 7, 'dup')"), "A inserts 'dup'");
    CHECK(swaits(b, "INSERT INTO ou VALUES (8, 8, 'dup')"), "B's 'dup' waits for A");
    CHECK(sok(a, "ROLLBACK") && sok(b, "INSERT INTO ou VALUES (8, 8, 'dup')"), "after A's rollback B's 'dup' goes in");
    // un valore UNIQUE che non si conosce prima di eseguire (espressione): la tabella intera, come prima
    CHECK(sok(a, "BEGIN") && sok(a, "INSERT INTO ou VALUES (9, 9, CONCAT('q', 1))"), "A inserts a computed UNIQUE value");
    CHECK(swaits(b, "INSERT INTO ou VALUES (9, 10, 'w')"), "B waits: a computed UNIQUE value takes the table");
    CHECK(sok(a, "COMMIT") && sok(b, "INSERT INTO ou VALUES (9, 10, 'w')") && sn(a, "SELECT COUNT(*) FROM ou") == 6, "both in after A's commit");
    db_set_lock_wait_timeout(30000);
    db_session_end(a);
    db_session_end(b);
    ok("USE a");
}

// la sessione predefinita (l'editor della GUI) e una sessione entrata senza tenere il motore (l'endpoint SQL via HTTP:
// db_session_enter, più istruzioni, db_session_leave): una query della GUI fra due istruzioni della richiesta girava
// con lo stato della richiesta (il suo database, il suo utente, la sua transazione)
typedef struct { atomic_int* stop; int rounds; } IsoArg;
static void* iso_thread(void* p) {
    IsoArg* a = p;
    DbSession* s = db_session_new();
    enter_wait(s); ok("USE iso_b"); db_session_leave(s);
    while (!atomic_load(a->stop)) {
        enter_wait(s);
        QueryResult* r = db_execute("SELECT 1"); db_result_free(r);
        r = db_execute("SELECT COUNT(*) FROM t"); db_result_free(r);
        r = db_execute("SELECT 2"); db_result_free(r);
        db_session_leave(s);
        a->rounds++;
    }
    db_session_end(s);
    return NULL;
}
static void default_session_iso_test(void) {
    ok("CREATE DATABASE iso_a"); ok("CREATE DATABASE iso_b"); ok("USE iso_b"); ok("CREATE TABLE t (id INT PRIMARY KEY)"); ok("USE iso_a");
    atomic_int stop = 0;
    IsoArg ia[2] = { { &stop, 0 }, { &stop, 0 } };
    pthread_t th[2];
    for (int i = 0; i < 2; i++) pthread_create(&th[i], NULL, iso_thread, &ia[i]);
    int wrong = 0, total = 0;
    char seen[96] = "";
    double t_end = now_ms() + 1500;
    while (now_ms() < t_end) {
        QueryResult* r = db_execute("SELECT DATABASE()");
        total++;
        const char* v = r && r->success && r->num_rows == 1 && !r->rows[0].cells[0].is_null ? r->rows[0].cells[0].value : NULL;
        if (!v || strcmp(v, "iso_a")) { if (!wrong) snprintf(seen, sizeof(seen), "%.80s", v ? v : r && !r->success ? r->error : "NULL"); wrong++; }
        db_result_free(r);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < 2; i++) pthread_join(th[i], NULL);
    CHECK(ia[0].rounds > 10 && ia[1].rounds > 10, "the request threads worked (%d, %d rounds)", ia[0].rounds, ia[1].rounds);
    CHECK(wrong == 0, "the default session never ran inside another session: %d of %d queries saw %s", wrong, total, seen);
    ok("USE a");
}

// P1.22: una DDL aspetta solo le transazioni che hanno usato le sue tabelle (metadata lock per tabella, come MySQL)
static void ddl_mdl_test(void) {
    ok("CREATE DATABASE md");
    ok("USE md");
    ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    ok("CREATE TABLE u (id INT PRIMARY KEY, v INT)");
    ok("CREATE TABLE p (id INT PRIMARY KEY)");
    ok("CREATE TABLE c (id INT PRIMARY KEY, pid INT, FOREIGN KEY (pid) REFERENCES p(id))");
    for (int i = 1; i <= 50; i++) {
        char q[96];
        snprintf(q, sizeof(q), "INSERT INTO t VALUES (%d, %d)", i, i);
        ok(q);
        snprintf(q, sizeof(q), "INSERT INTO u VALUES (%d, %d)", i, i);
        ok(q);
    }
    ok("INSERT INTO p VALUES (1)");
    DbSession* a = db_session_new();
    DbSession* b = db_session_new();
    sok(a, "USE md");
    sok(b, "USE md");
    db_set_lock_wait_timeout(300);
    // A ha letto t: le DDL su altre tabelle passano subito, quella su t aspetta il COMMIT
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT SUM(v) FROM t") == 1275, "A reads t in a transaction");
    CHECK(sok(b, "CREATE TABLE z (x INT)"), "CREATE TABLE of another session does not wait for A");
    CHECK(sok(b, "ALTER TABLE u ADD COLUMN k INT") && sok(b, "CREATE INDEX iu ON u (v)"), "ALTER / CREATE INDEX on another table do not wait");
    CHECK(!sok(b, "ALTER TABLE t ADD COLUMN k INT"), "ALTER TABLE t waits for A (lock wait timeout)");
    CHECK(!sok(b, "TRUNCATE TABLE t") && !sok(b, "DROP TABLE t"), "TRUNCATE / DROP of t wait for A too");
    CHECK(sok(a, "COMMIT") && sok(b, "ALTER TABLE t ADD COLUMN k INT"), "after A's COMMIT the ALTER goes through");
    // A scrive t senza confermare: le DDL altrove passano, il ROLLBACK di A rimette t com'era
    CHECK(sok(a, "BEGIN") && sok(a, "UPDATE t SET v = v + 1000") && sok(a, "INSERT INTO t (id, v) VALUES (99, 99)"), "A writes t");
    CHECK(sok(b, "DROP TABLE z") && sok(b, "CREATE TABLE z2 (x INT)") && sok(b, "ALTER TABLE u DROP COLUMN k"), "DDL elsewhere while A has uncommitted rows");
    CHECK(sok(a, "ROLLBACK") && sn(b, "SELECT SUM(v) FROM t") == 1275 && sn(b, "SELECT COUNT(*) FROM t") == 50, "A's ROLLBACK after the DDL: t as before (%lld)",
          sn(b, "SELECT SUM(v) FROM t"));
    CHECK(sok(a, "BEGIN") && sok(a, "UPDATE u SET v = v + 1 WHERE id = 1") && sok(b, "CREATE TABLE z3 (x INT)") && sok(a, "COMMIT") &&
          sn(b, "SELECT v FROM u WHERE id = 1") == 2, "A's COMMIT after another session's DDL keeps its rows");
    // chiavi esterne: chi ha letto il padre ferma una DDL sulla figlia (che controlla il padre)
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT COUNT(*) FROM p") == 1 && !sok(b, "ALTER TABLE c ADD COLUMN k INT") && sok(a, "COMMIT") &&
          sok(b, "ALTER TABLE c ADD COLUMN k INT"), "a DDL on the child waits for a transaction that read the parent");
    // deadlock incrociato: A ha letto t e vuole cambiare u, B ha letto u e vuole cambiare t
    db_set_lock_wait_timeout(10000);
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT COUNT(*) FROM t") == 50 && sok(b, "BEGIN") && sn(b, "SELECT COUNT(*) FROM u") == 50, "A reads t, B reads u");
    DlArg x = { a, "ALTER TABLE u ADD COLUMN d1 INT", false, "" }, y = { b, "ALTER TABLE t ADD COLUMN d2 INT", false, "" };
    pthread_t tx, ty;
    pthread_create(&tx, NULL, dl_thread, &x);
    usleep(50000);
    pthread_create(&ty, NULL, dl_thread, &y);
    pthread_join(tx, NULL);
    pthread_join(ty, NULL);
    CHECK(x.ok != y.ok && strstr(x.ok ? y.err : x.err, "Deadlock"), "crossed DDL: one wins, the other gets a deadlock: %d %d (%s / %s)", x.ok, y.ok, x.err, y.err);
    if (db_session_in_transaction(a)) sok(a, "ROLLBACK");
    if (db_session_in_transaction(b)) sok(b, "ROLLBACK");
    // quello che non sa dire le sue tabelle aspetta tutti, come prima
    CHECK(sok(a, "BEGIN") && sn(a, "SELECT COUNT(*) FROM t") == 50, "A reads t again");
    db_set_lock_wait_timeout(300);
    CHECK(!sok(b, "DROP DATABASE IF EXISTS nonexistent_db"), "DROP DATABASE still waits for every open transaction");
    CHECK(sok(a, "COMMIT"), "A commits");
    db_set_lock_wait_timeout(30000);
    db_session_end(a);
    db_session_end(b);
    ok("USE a");
}

// P1.17: SELECT di una sessione con una transazione aperta sulla via parallela (db_session_read): proprie modifiche
// visibili, quelle non confermate di altri no, REPEATABLE READ con la stessa vista della via normale
static long long pr(DbSession* s, const char* sql, bool* refused) {
    *refused = false;
    QueryResult* r = db_session_read(s, sql, NULL, 0, NULL, refused);
    long long v = !*refused && r && r->success && r->num_rows && r->rows[0].cells[0].value ? atoll(r->rows[0].cells[0].value) : -1;
    if (!*refused && r && !r->success) fprintf(stderr, "parallel read in tx: %s\n", r->error);
    db_result_free(r);
    return v;
}
static void txread_test(void) {
    CHECK(ok("CREATE DATABASE txr") && ok("USE txr") && ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)") &&
          ok("INSERT INTO t SELECT x, 1 FROM GENERATE_SERIES(1, 1000) AS g(x)"), "tx read table");
    DbSession* a = db_session_new();
    DbSession* b = db_session_new();
    bool rf;
    // questo blocco prova READ COMMITTED: il predefinito ora è REPEATABLE READ, quindi lo si chiede esplicitamente
    CHECK(sok(a, "USE txr") && sok(b, "USE txr") && sok(a, "SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED") &&
          sok(a, "BEGIN") && sok(a, "UPDATE t SET v = 5 WHERE id = 1") &&
          sok(a, "INSERT INTO t VALUES (2000, 100)") && sok(a, "DELETE FROM t WHERE id = 2"), "a writes in its transaction");
    CHECK(sok(b, "BEGIN") && sok(b, "UPDATE t SET v = 50 WHERE id = 3"), "b has an uncommitted change");
    long long v = pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(!rf && v == 1000 - 1 + 5 + 100 - 1, "RC: parallel read in a transaction sees its own changes, not b's: %lld (refused %d)", v, rf);
    v = pr(a, "SELECT v FROM t WHERE id = 1", &rf);
    CHECK(!rf && v == 5, "RC: own update by key: %lld", v);
    v = pr(a, "SELECT COUNT(*) FROM t WHERE id IN (2, 2000)", &rf);
    CHECK(!rf && v == 1, "RC: own insert and delete by key: %lld", v);
    pr(a, "SELECT v FROM t WHERE id = 1 FOR UPDATE", &rf);
    CHECK(rf, "FOR UPDATE in a transaction takes the normal path");
    CHECK(sok(b, "COMMIT"), "b commits");
    v = pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(!rf && v == 1000 - 1 + 5 + 100 - 1 + 49, "RC: the next statement sees b's commit: %lld", v);
    CHECK(sok(a, "ROLLBACK"), "a rolls back");
    // REPEATABLE READ: la vista presa dalla via parallela vale anche per la via normale, e viceversa
    CHECK(sok(a, "SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ") && sok(a, "BEGIN"), "RR transaction");
    long long s0 = pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(!rf && s0 == 1049, "RR: first read on the parallel path: %lld", s0);
    CHECK(sok(b, "UPDATE t SET v = v + 1"), "b commits a change to every row");
    v = pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(!rf && v == s0 && sn(a, "SELECT SUM(v) FROM t") == s0, "RR: same snapshot on both paths: %lld / %lld", v, sn(a, "SELECT SUM(v) FROM t"));
    CHECK(sok(a, "UPDATE t SET v = 0 WHERE id = 10"), "own update on the latest version");
    v = pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(!rf && v == s0 - 1, "RR: own change visible on the parallel path: %lld", v);
    CHECK(sok(a, "COMMIT") && pr(a, "SELECT SUM(v) FROM t", &rf) == 2049 - 2 && !rf, "after COMMIT the latest version");
    CHECK(sok(a, "SET SESSION TRANSACTION ISOLATION LEVEL SERIALIZABLE") && sok(a, "BEGIN"), "SERIALIZABLE transaction");
    pr(a, "SELECT SUM(v) FROM t", &rf);
    CHECK(rf, "SERIALIZABLE reads take the normal path (locks)");
    CHECK(sok(a, "COMMIT"), "commit");
    db_session_end(a);
    db_session_end(b);
}

// P1.17, lettura multipla: letture lunghe su più tabelle (JOIN, UNION, vista, subquery) mentre uno scrittore sposta
// importi da una tabella all'altra: ogni lettura vede il totale di un commit, e anche queste letture cedono il motore
static atomic_int g_mt_stop, g_mt_kind;
static atomic_long g_mt_reads, g_mt_bad, g_mt_err;
static const char* const g_mt_sql[] = {
    "SELECT COUNT(*), SUM(a.v + b.v) FROM ma a JOIN mb b ON a.id = b.id",
    "SELECT SUM(v) FROM ma UNION ALL SELECT SUM(v) FROM mb",
    "SELECT COUNT(*), SUM(a.v + b.v) FROM ma a JOIN vb b ON b.id = a.id WHERE a.s LIKE 'r%'",
    "SELECT SUM(v) + (SELECT SUM(v) FROM mb) FROM ma",
    "SELECT COUNT(*), SUM(x) FROM (SELECT v AS x FROM ma UNION ALL SELECT v FROM mb) AS u",
    "WITH a AS (SELECT id, v FROM ma), b AS (SELECT id, v FROM mb) SELECT COUNT(*), SUM(a.v + b.v) FROM a JOIN b ON a.id = b.id",
    "SELECT COUNT(*), SUM(t) FROM (SELECT a.v + b.v AS t FROM ma a LEFT JOIN mb b ON b.id = a.id) AS j",
    "SELECT COUNT(*), SUM(s) FROM (SELECT a.id, SUM(a.v + b.v) AS s FROM ma a JOIN mb b ON a.id = b.id GROUP BY a.id) AS g",
    "SELECT COUNT(*), SUM(a.v + (SELECT b.v FROM mb b WHERE b.id = a.id)) FROM ma a",
};
#define MT_N 20000
static void* mt_reader(void* a) {
    (void)a;
    while (!atomic_load(&g_mt_stop)) {
        int k = atomic_load(&g_mt_kind);
        bool refused = false;
        QueryResult* r = db_execute_readonly(g_mt_sql[k], "mt", NULL, 0, &refused);
        if (refused || !r || !r->success) {
            if (atomic_fetch_add(&g_mt_err, 1) < 3) fprintf(stderr, "multi read %d: %s\n", k, refused ? "refused" : r ? r->error : "?");
        } else {
            long long total = 0, cnt = MT_N;
            if (k == 1) { for (int i = 0; i < r->num_rows; i++) total += atoll(r->rows[i].cells[0].value); if (r->num_rows != 2) cnt = -1; }
            else if (k == 3) total = atoll(r->rows[0].cells[0].value);
            else { cnt = atoll(r->rows[0].cells[0].value); total = atoll(r->rows[0].cells[1].value); }
            long long want_cnt = k == 4 ? 2 * MT_N : MT_N;
            if ((total != 20LL * MT_N || cnt != want_cnt) && atomic_fetch_add(&g_mt_bad, 1) < 3)
                fprintf(stderr, "multi read %d: %lld rows, total %lld\n", k, cnt, total);
            atomic_fetch_add(&g_mt_reads, 1);
        }
        db_result_free(r);
    }
    return NULL;
}
static void multi_read_test(void) {
    CHECK(ok("CREATE DATABASE mt") && ok("USE mt") && ok("CREATE TABLE ma (id INT PRIMARY KEY, v INT, s VARCHAR(400))") &&
          ok("CREATE TABLE mb (id INT PRIMARY KEY, v INT, s VARCHAR(400))") &&
          ok("INSERT INTO ma SELECT x, 10, CONCAT('riga ', x) FROM GENERATE_SERIES(1, 20000) AS g(x)") &&
          ok("INSERT INTO mb SELECT x, 10, CONCAT('riga ', x) FROM GENERATE_SERIES(1, 20000) AS g(x)") &&
          ok("CREATE VIEW vb AS SELECT id, v FROM mb"), "multi read tables");
    unsigned seed = 11;
    char q[300], q2[300], q3[300];
    for (int kind = 0; kind < (int)(sizeof(g_mt_sql) / sizeof(g_mt_sql[0])); kind++) {
        atomic_store(&g_mt_stop, 0);
        atomic_store(&g_mt_kind, kind);
        long r0 = atomic_load(&g_mt_reads);
        pthread_t th[2];
        for (int i = 0; i < 2; i++) pthread_create(&th[i], NULL, mt_reader, NULL);
        unsigned long long y0 = db_reader_yields();
        int nw = 0, failed = 0;
        // a tempo minimo, poi finché non si è visto quel che serve: sotto TSan, su macchine lente, una lettura tiene il
        // motore per secondi dopo la scansione (postscan_yield_test prova quella parte)
        double t0 = now_ms(), el;
        while ((el = now_ms() - t0) < 700 || (el < 30000 && (nw <= 20 || db_reader_yields() == y0))) {
            int a = 1 + (int)(rand_r(&seed) % MT_N), b = 1 + (int)(rand_r(&seed) % MT_N), op = (int)(rand_r(&seed) % 4);
            const char* ta = rand_r(&seed) % 2 ? "ma" : "mb";
            bool g = true;
            if (op == 0) {                                // da una tabella all'altra
                snprintf(q, sizeof(q), "UPDATE ma SET v = v - 3 WHERE id = %d", a);
                snprintf(q2, sizeof(q2), "UPDATE mb SET v = v + 3 WHERE id = %d", b);
                g = ok("BEGIN") && ok(q) && ok(q2) && ok("COMMIT");
            } else if (op == 1) {                         // riga che cresce: si sposta di pagina
                snprintf(q, sizeof(q), "UPDATE %s SET s = CONCAT(s, REPEAT('r', 120)) WHERE id = %d AND LENGTH(s) < 300", ta, a);
                g = ok(q);
            } else if (op == 2) {                         // cancellata e rimessa (stessa chiave) in un altro posto
                snprintf(q, sizeof(q), "INSERT INTO %s SELECT id + 100000, v, s FROM %s WHERE id = %d", ta, ta, a);
                snprintf(q2, sizeof(q2), "DELETE FROM %s WHERE id = %d", ta, a);
                snprintf(q3, sizeof(q3), "UPDATE %s SET id = %d WHERE id = %d", ta, a, a + 100000);
                g = ok("BEGIN") && ok(q) && ok(q2) && ok(q3) && ok("COMMIT");
            } else {                                      // annullata, su tutte e due
                snprintf(q, sizeof(q), "UPDATE ma SET v = v + 50 WHERE id = %d", a);
                snprintf(q2, sizeof(q2), "DELETE FROM mb WHERE id = %d", b);
                g = ok("BEGIN") && ok(q) && ok(q2) && ok("INSERT INTO mb VALUES (999999, 77, 'r')") && ok("ROLLBACK");
            }
            if (!g) { failed++; ok("ROLLBACK"); }
            nw++;
        }
        atomic_store(&g_mt_stop, 1);
        for (int i = 0; i < 2; i++) pthread_join(th[i], NULL);
        printf("multi read %d: %ld reads, %d writes in %.1f s, %llu yields, skips so far %llu/%llu/%llu\n", kind,
               atomic_load(&g_mt_reads) - r0, nw, el / 1000, db_reader_yields() - y0, db_reader_skips(0), db_reader_skips(1), db_reader_skips(2));
        CHECK(failed == 0, "multi read %d: writes during the reads (%d, %d failed)", kind, nw, failed);
        CHECK(atomic_load(&g_mt_reads) > r0, "multi read %d: reads done (%ld)", kind, atomic_load(&g_mt_reads) - r0);
        CHECK(db_reader_yields() > y0, "multi read %d gave the engine to writers (%llu times)", kind, db_reader_yields() - y0);
    }
    CHECK(atomic_load(&g_mt_bad) == 0 && atomic_load(&g_mt_err) == 0, "multi reads always saw one committed total (%ld of %ld bad, %ld errors)",
          atomic_load(&g_mt_bad), atomic_load(&g_mt_reads), atomic_load(&g_mt_err));
    CHECK(num("SELECT SUM(v) FROM ma") + num("SELECT SUM(v) FROM mb") == 20LL * MT_N && num("SELECT COUNT(*) FROM mb") == MT_N, "final totals");
}

// T7: dopo la scansione (join, gruppi, subquery correlate, ordinamento) una lettura lunga cede il motore agli
// scrittori. Tabelle di poche pagine: quasi tutto il tempo è sulle righe già caricate
enum { PS_N = 2000 };
static const char* g_ps_sql[] = {   // ognuna vale 20 * PS_N se ha letto un solo totale confermato
    "SELECT SUM(a.v + b.v) DIV 2000 FROM pa a JOIN pb b ON a.id + b.id > 0",
    "SELECT SUM(t) DIV 2000 FROM (SELECT a.id % 7 AS g, SUM(a.v + b.v) AS t FROM pa a JOIN pb b ON a.id + b.id > 0 GROUP BY a.id % 7) d",
    "SELECT SUM(a.v) + SUM((SELECT SUM(b.v) FROM pb b WHERE b.id + a.id > 0)) DIV 2000 FROM pa a",
    "SELECT (SELECT SUM(v) FROM pa) + (SELECT SUM(v) FROM pb) FROM pa a ORDER BY (SELECT COUNT(*) FROM pb b WHERE b.id + a.id > 0) LIMIT 1",
    "SELECT MAX(t) FROM (SELECT DISTINCT (SELECT SUM(v) FROM pa) + (SELECT SUM(v) FROM pb) + 0 * (SELECT COUNT(*) FROM pb b WHERE b.id + a.id > 0) AS t FROM pa a) d",
};
static atomic_int g_ps_done;
static char g_ps_out[200];
static void* ps_reader(void* arg) {
    bool refused = false;
    QueryResult* r = db_execute_readonly((const char*)arg, "ps", NULL, 0, &refused);
    snprintf(g_ps_out, sizeof(g_ps_out), "%.199s", refused ? "refused" : !r ? "no result" : !r->success ? r->error : r->num_rows == 1 && r->rows[0].cells[0].value ? r->rows[0].cells[0].value : "rows");
    if (r) db_result_free(r);
    atomic_store(&g_ps_done, 1);
    return NULL;
}
static void postscan_yield_test(void) {
    CHECK(ok("CREATE DATABASE ps") && ok("USE ps") && ok("CREATE TABLE pa (id INT PRIMARY KEY, v INT)") && ok("CREATE TABLE pb (id INT PRIMARY KEY, v INT)") &&
          ok("INSERT INTO pa SELECT x, 10 FROM GENERATE_SERIES(1, 2000) AS g(x)") &&
          ok("INSERT INTO pb SELECT x, 10 FROM GENERATE_SERIES(1, 2000) AS g(x)"), "post-scan tables");
    for (int k = 0; k < (int)(sizeof(g_ps_sql) / sizeof(g_ps_sql[0])); k++) {
        atomic_store(&g_ps_done, 0);
        pthread_t th;
        double t0 = now_ms(), worst = 0;
        pthread_create(&th, NULL, ps_reader, (void*)g_ps_sql[k]);
        int nw = 0, failed = 0;
        while (!atomic_load(&g_ps_done)) {
            char q[100], q2[100];
            snprintf(q, sizeof(q), "UPDATE pa SET v = v - 3 WHERE id = %d", 1 + nw * 7 % PS_N);
            snprintf(q2, sizeof(q2), "UPDATE pb SET v = v + 3 WHERE id = %d", 1 + nw * 13 % PS_N);
            double w0 = now_ms();
            if (!(ok("BEGIN") && ok(q) && ok(q2) && ok("COMMIT"))) { failed++; ok("ROLLBACK"); }
            if (now_ms() - w0 > worst) worst = now_ms() - w0;
            nw++;
        }
        pthread_join(th, NULL);
        printf("post-scan %d: %d writes in %.0f ms, slowest %.0f ms, result %s\n", k, nw, now_ms() - t0, worst, g_ps_out);
        CHECK(failed == 0 && nw >= 20, "post-scan %d: writers went on during the read (%d writes, %d failed)", k, nw, failed);
        CHECK(!strcmp(g_ps_out, "40000"), "post-scan %d: one committed total (%s)", k, g_ps_out);
        bool refused = false;                             // e il tempo massimo la ferma anche lì
        t0 = now_ms();
        QueryResult* r = db_execute_readonly(g_ps_sql[k], "ps", NULL, 15, &refused);
        double ms = now_ms() - t0;
        CHECK(!refused && r && !r->success, "post-scan %d: stopped by a 15 ms limit (%.0f ms, %s)", k, ms, r && r->success ? "completed" : r ? r->error : "no result");
        printf("post-scan %d: 15 ms limit, stopped after %.0f ms: %s\n", k, ms, r ? r->error : "");
        db_result_free(r);
    }
}

// P1.17 fase 2: letture in parallelo durante uno statement di scrittura lungo (cessioni del motore)
static atomic_int g_lw_on, g_lw_stop;
static atomic_long g_lw_reads, g_lw_bad, g_lw_refused;
static void* lw_reader(void* a) {
    (void)a;
    while (!atomic_load(&g_lw_stop)) {
        if (!atomic_load(&g_lw_on)) { usleep(50); continue; }
        bool refused = false;
        QueryResult* r = db_execute_readonly("SELECT SUM(v), COUNT(*) FROM t", "lw", NULL, 0, &refused);
        if (refused) atomic_fetch_add(&g_lw_refused, 1);
        else if (r && r->success && r->num_rows == 1) {
            long long sum = atoll(r->rows[0].cells[0].value);
            if (atomic_load(&g_lw_on)) atomic_fetch_add(&g_lw_reads, 1);
            if (sum != 0 && sum != 60000) atomic_fetch_add(&g_lw_bad, 1);   // mai una somma a metà dell'UPDATE
        }
        db_result_free(r);
    }
    return NULL;
}
unsigned long long db_writer_yields(void);
// la pulizia alla fine di una scrittura lunga (righe vecchie e nuove da liberare) cede il motore come la scrittura:
// dopo l'ultima riga scritta il punto di cessione torna ancora (prima: ~50 ms ferme su 500 000 righe). In un processo
// a parte: i due hook del test sostituiscono quelli del motore
#include "src/query/executor.h"
static long g_fy_after, g_fy_before, g_fy_rows;
static void fy_row(const char* db, const TableSchema* ts, uint8_t type, const Tuple* n, const Tuple* o) { g_fy_after = 0; g_fy_rows++; }
static void fy_yield(void) { g_fy_after++; if (!g_fy_rows) g_fy_before++; }
static void free_yield_test(void) {
    if (system("rm -rf sv_sess_fy && mkdir -p sv_sess_fy") != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        if (!db_init("sv_sess_fy")) _exit(2);
        if (!ok("CREATE DATABASE f") || !ok("USE f") || !ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)") ||
            !ok("INSERT INTO t SELECT x, 0 FROM GENERATE_SERIES(1, 20000) AS g(x)")) _exit(3);
        executor_set_row_hook(fy_row);
        executor_set_yield_hook(fy_yield);
        if (!ok("UPDATE t SET v = 1")) _exit(4);
        long upd = g_fy_after;
        if (!ok("DELETE FROM t WHERE id > 10000")) _exit(5);
        if (upd < 4 || g_fy_after < 2) _exit(10 + (int)(upd > 9 ? 9 : upd));
        // INSERT … SELECT: la SELECT intera si calcola prima della prima riga scritta (P9)
        if (!ok("CREATE TABLE u (id INT PRIMARY KEY, v INT)")) _exit(6);
        g_fy_rows = g_fy_before = 0;
        if (!ok("INSERT INTO u SELECT x, 1 FROM GENERATE_SERIES(1, 20000) AS g(x)")) _exit(7);
        _exit(g_fy_before >= 4 ? 0 : 20 + (int)(g_fy_before > 9 ? 9 : g_fy_before));
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "UPDATE / DELETE yield while freeing their rows, INSERT … SELECT while computing the SELECT (exit %d)", WEXITSTATUS(st));
    if (system("rm -rf sv_sess_fy")) {}
}

// P8: CREATE / DROP / ALTER INDEX non toccano le righe: l'indice in memoria della chiave primaria già costruito resta
// (prima buttato: la prima lettura dopo rileggeva la tabella tenendo il lock, 56 ms su 500 000 righe)
struct MemIndex* mi_peek(const char* db, const char* table, const char* col);
static void index_keep_test(void) {
    CHECK(ok("CREATE DATABASE ik") && ok("USE ik") && ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)") &&
          ok("INSERT INTO t SELECT x, x % 7 FROM GENERATE_SERIES(1, 5000) AS g(x)") && num("SELECT v FROM t WHERE id = 50") == 1,
          "index keep table");
    struct MemIndex* pk = mi_peek("ik", "t", "id");
    CHECK(pk != NULL, "primary key index built by the lookup");
    bool ddl = ok("CREATE INDEX iv ON t (v)") && ok("ALTER TABLE t RENAME INDEX iv TO iv2") && ok("ALTER TABLE t ALTER INDEX iv2 INVISIBLE") &&
               ok("ALTER TABLE t ALTER INDEX iv2 VISIBLE");
    CHECK(ddl && mi_peek("ik", "t", "id") == pk, "CREATE / ALTER INDEX keep the primary key index (%p -> %p)", (void*)pk, (void*)mi_peek("ik", "t", "id"));
    CHECK(ok("INSERT INTO t VALUES (9001, 3)") && ok("DELETE FROM t WHERE id = 50") && num("SELECT COUNT(*) FROM t WHERE v = 3") == 715 &&
          num("SELECT v FROM t WHERE id = 9001") == 3 && num("SELECT COUNT(*) FROM t WHERE id = 50") == 0, "both indexes right after more writes");
    CHECK(ok("DROP INDEX iv2 ON t") && mi_peek("ik", "t", "id") == pk && num("SELECT COUNT(*) FROM t WHERE v = 3") == 715, "DROP INDEX keeps it too");
    // P7: OPTIMIZE (VACUUM: le righe non si spostano) lo tiene, REPAIR lo butta
    CHECK(ok("DELETE FROM t WHERE id > 4000") && ok("OPTIMIZE TABLE t") && mi_peek("ik", "t", "id") == pk &&
          num("SELECT v FROM t WHERE id = 3999") == 3999 % 7 && num("SELECT COUNT(*) FROM t WHERE id = 4001") == 0, "OPTIMIZE keeps it");
    CHECK(ok("REPAIR TABLE t") && mi_peek("ik", "t", "id") == NULL && num("SELECT v FROM t WHERE id = 3999") == 3999 % 7, "REPAIR rebuilds it");
}

// una radice liberata dal VACUUM e riusata da una tabella nuova: le righe vanno nella sua catena, non in quella di
// prima (la coda della tabella abbandonata da un ALTER restava nota e l'heap si apriva da lì)
static void reused_root_test(void) {
    CHECK(ok("CREATE DATABASE rz") && ok("USE rz") && ok("CREATE TABLE t (id INT PRIMARY KEY, s VARCHAR(200))") &&
          ok("INSERT INTO t SELECT x, REPEAT('x', 150) FROM GENERATE_SERIES(1, 60) AS g(x)") &&
          ok("ALTER TABLE t ADD COLUMN z INT") && ok("VACUUM"), "abandoned chain freed");
    int bad = 0;
    for (int k = 0; k < 8; k++) {
        char q[160];
        snprintf(q, sizeof q, "CREATE TABLE n%d (id INT PRIMARY KEY, v INT)", k);
        ok(q);
        snprintf(q, sizeof q, "INSERT INTO n%d SELECT x, x FROM GENERATE_SERIES(1, 20) AS g(x)", k);
        ok(q);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM n%d WHERE v > 0", k);
        if (num(q) != 20) bad++;
    }
    CHECK(bad == 0 && num("SELECT COUNT(*) FROM t WHERE id > 0") == 60, "new tables on reused pages see their rows (%d wrong)", bad);
}

static atomic_int g_lw_alt;
static atomic_long g_lw_treads;
// a NULL: letture di u; altrimenti di t stessa (P7: entrano mentre l'ALTER copia, vedono la tabella di prima)
static void* lw_reader_u(void* a) {
    while (!atomic_load(&g_lw_stop)) {
        if (!atomic_load(&g_lw_on)) { usleep(50); continue; }
        bool refused = false;
        QueryResult* r = db_execute_readonly(a ? "SELECT COUNT(*), SUM(v) FROM t WHERE id > 0" : "SELECT COUNT(*) FROM u", "lw", NULL, 0, &refused);
        if (r && r->success && atomic_load(&g_lw_on)) atomic_fetch_add(&g_lw_reads, 1);
        if (a && refused) atomic_fetch_add(&g_lw_refused, 1);
        if (a && r && r->success && r->num_rows == 1) {
            if (atoll(r->rows[0].cells[0].value) != 30000 || atoll(r->rows[0].cells[1].value) != 30000) atomic_fetch_add(&g_lw_bad, 1);
            else if (atomic_load(&g_lw_alt)) atomic_fetch_add(&g_lw_treads, 1);
        }
        db_result_free(r);
    }
    return NULL;
}

static void long_write_test(void) {
    CHECK(ok("CREATE DATABASE lw") && ok("USE lw") && ok("CREATE TABLE t (id INT PRIMARY KEY, v INT, s VARCHAR(20))") &&
          ok("INSERT INTO t SELECT x, 0, CONCAT('riga ', x) FROM GENERATE_SERIES(1, 60000) AS g(x)"), "long write table");
    pthread_t th[5];
    for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, lw_reader, NULL);
    unsigned long long y0 = db_writer_yields();
    atomic_store(&g_lw_on, 1);
    usleep(2000);
    bool upd = ok("UPDATE t SET v = 1 WHERE s LIKE 'riga%'");
    atomic_store(&g_lw_on, 0);
    atomic_store(&g_lw_stop, 1);
    for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
    CHECK(upd && num("SELECT SUM(v) FROM t") == 60000, "long UPDATE done");
    CHECK(atomic_load(&g_lw_bad) == 0, "readers never saw a half-done UPDATE (%ld bad sums)", atomic_load(&g_lw_bad));
    CHECK(atomic_load(&g_lw_refused) == 0, "reads during the UPDATE were not refused (%ld)", atomic_load(&g_lw_refused));
    CHECK(db_writer_yields() > y0 && atomic_load(&g_lw_reads) > 0, "the UPDATE let readers in (%llu yields, %ld reads)",
          db_writer_yields() - y0, atomic_load(&g_lw_reads));
    CHECK(ok("DELETE FROM t WHERE id > 30000") && num("SELECT COUNT(*) FROM t") == 30000, "long DELETE");
    // P7: ALTER TABLE lascia entrare le letture mentre copia le righe, delle altre tabelle e di t stessa (com'era
    // prima dell'ALTER); con più operazioni no
    CHECK(ok("CREATE TABLE u (id INT PRIMARY KEY)") && ok("INSERT INTO u VALUES (5)"), "other table");
    atomic_store(&g_lw_stop, 0);
    atomic_store(&g_lw_reads, 0);
    atomic_store(&g_lw_bad, 0);
    atomic_store(&g_lw_refused, 0);
    for (int i = 0; i < 5; i++) pthread_create(&th[i], NULL, lw_reader_u, i < 3 ? NULL : (void*)1);
    atomic_store(&g_lw_on, 1);
    usleep(2000);
    y0 = db_writer_yields();
    atomic_store(&g_lw_alt, 1);
    bool alt = ok("ALTER TABLE t ADD COLUMN w INT DEFAULT 3");
    atomic_store(&g_lw_alt, 0);
    unsigned long long ya = db_writer_yields() - y0;
    long ra = atomic_load(&g_lw_reads), ta = atomic_load(&g_lw_treads);
    y0 = db_writer_yields();
    bool alt2 = ok("ALTER TABLE t ADD COLUMN x INT DEFAULT 4, ADD COLUMN y INT DEFAULT 5");
    unsigned long long yb = db_writer_yields() - y0;
    atomic_store(&g_lw_on, 0);
    atomic_store(&g_lw_stop, 1);
    for (int i = 0; i < 5; i++) pthread_join(th[i], NULL);
    CHECK(alt && alt2 && num("SELECT SUM(w) + SUM(x) + SUM(y) FROM t") == 30000 * 12, "ALTER during reads: rows copied");
    CHECK(ya > 0 && ra > 0, "the ALTER let readers of another table in (%llu yields, %ld reads)", ya, ra);
    // (prima: le 2 letture di t aspettavano la fine dell'ALTER, 3 contate qui; ora una o due a cessione, 7 cessioni)
    CHECK(ta > 4 && atomic_load(&g_lw_bad) == 0 && atomic_load(&g_lw_refused) == 0,
          "reads of the table itself during the ALTER saw it as before (%ld reads, %ld bad, %ld refused)", ta,
          atomic_load(&g_lw_bad), atomic_load(&g_lw_refused));
    CHECK(yb == 0, "an ALTER with more operations does not (%llu yields)", yb);
    // P7: l'ALTER costruisce gli indici in memoria mentre copia: la prima lettura dopo non rilegge la tabella
    CHECK(num("SELECT v FROM t WHERE id = 7") == 1 && mi_peek("lw", "t", "id") != NULL, "primary key index before ALTER");
    bool alt3 = ok("ALTER TABLE t ADD COLUMN z INT DEFAULT 6");
    struct MemIndex* pk = mi_peek("lw", "t", "id");
    CHECK(alt3 && pk != NULL, "ALTER rebuilt the primary key index while copying");
    CHECK(num("SELECT z FROM t WHERE id = 29999") == 6 && num("SELECT COUNT(*) FROM t WHERE id = 30001") == 0 &&
          mi_peek("lw", "t", "id") == pk && num("SELECT w + x + y + z FROM t WHERE id = 1") == 18, "lookups right after the ALTER use it");
    CHECK(ok("ALTER TABLE t DROP COLUMN s") && mi_peek("lw", "t", "id") != NULL && num("SELECT z FROM t WHERE id = 3") == 6,
          "DROP COLUMN keeps it too");
}

// P1.23: corsie di scrittura. 8 thread, ognuno con la sua sessione e la sua tabella, UPDATE di una riga in
// autocommit con db_session_write: insieme, senza perdere aggiornamenti; i casi fuori corsia tornano alla via normale
#define LN_T 8
#define LN_ROWS 50
#define LN_OPS 3000
#define LN_SAME_T 4
#define LN_SAME_OPS 100000
typedef struct { int k, ops; bool same; long done, refused, failed; } LnArg;   // same: righe disgiunte di ln.same
static void* lane_writer(void* p) {
    LnArg* a = p;
    DbSession* s = db_session_new();
    char err[200], sql[96];
    if (!s || !db_session_use(s, "ln", NULL, err, sizeof(err))) { a->failed = LN_OPS; if (s) db_session_end(s); return NULL; }
    int ops = a->ops ? a->ops : LN_OPS;
    for (int i = 0; i < ops; i++) {
        if (a->same) snprintf(sql, sizeof(sql), "UPDATE same SET v = v + 1 WHERE id = %d", 1 + a->k + LN_SAME_T * (i % 10));
        else snprintf(sql, sizeof(sql), "UPDATE w%d SET v = v + 1 WHERE id = %d", a->k, 1 + i % LN_ROWS);
        bool refused = false;
        QueryResult* r = db_session_write(s, sql, NULL, &refused);
        if (refused) {                              // via normale, come farebbe il server
            a->refused++;
            enter_wait(s);
            r = db_execute(sql);
            db_session_leave(s);
        }
        if (r && r->success && r->rows_affected == 1) a->done++; else a->failed++;
        db_result_free(r);
    }
    db_session_end(s);
    return NULL;
}
static void lane_test(void) {
    char sql[160];
    CHECK(ok("CREATE DATABASE ln"), "lane database");
    for (int k = 0; k < LN_T; k++) {
        snprintf(sql, sizeof(sql), "CREATE TABLE ln.w%d (id INT PRIMARY KEY, v INT)", k);
        bool g = ok(sql);
        for (int i = 1; i <= LN_ROWS && g; i++) {
            snprintf(sql, sizeof(sql), "INSERT INTO ln.w%d VALUES (%d, 0)", k, i);
            g = ok(sql);
        }
        CHECK(g, "lane table w%d", k);
    }
    pthread_t th[LN_T];
    LnArg a[LN_T];
    for (int k = 0; k < LN_T; k++) { a[k] = (LnArg){ .k = k }; pthread_create(&th[k], NULL, lane_writer, &a[k]); }
    long done = 0, nref = 0, failed = 0;
    for (int k = 0; k < LN_T; k++) { pthread_join(th[k], NULL); done += a[k].done; nref += a[k].refused; failed += a[k].failed; }
    CHECK(failed == 0 && done == (long)LN_T * LN_OPS, "8 lane writers: %ld done, %ld failed", done, failed);
    CHECK(nref < done / 2, "most writes went through the lanes (%ld of %ld refused)", nref, done);
    bool same = true;
    for (int k = 0; k < LN_T; k++) {
        snprintf(sql, sizeof(sql), "SELECT SUM(v) FROM ln.w%d", k);
        long long v = num(sql);
        if (v != LN_OPS) { same = false; printf("  w%d: SUM(v) = %lld (want %d)\n", k, v, LN_OPS); }
    }
    CHECK(same, "no update lost: every table summed to %d", LN_OPS);

    // fuori corsia: più righe, chiave esterna, transazione aperta, non UPDATE
    DbSession* s = db_session_new();
    char err[200];
    CHECK(s && db_session_use(s, "ln", NULL, err, sizeof(err)), "lane session");
    CHECK(ok("CREATE TABLE ln.par (id INT PRIMARY KEY, v INT)") && ok("INSERT INTO ln.par VALUES (1, 0)") &&
          ok("CREATE TABLE ln.fig (id INT PRIMARY KEY, pid INT, v INT, FOREIGN KEY (pid) REFERENCES par(id))") &&
          ok("INSERT INTO ln.fig VALUES (1, 1, 0)"), "foreign key tables");
    const char* outside[] = {
        "UPDATE w0 SET v = v + 1",                                   // più righe: rifiutata prima di scrivere
        "UPDATE par SET v = 1 WHERE id = 1",                         // riferita da una chiave esterna
        "UPDATE fig SET v = 1 WHERE id = 1",                         // ha una chiave esterna
        "UPDATE w0 SET v = (SELECT 1) WHERE id = 1",                 // sottoquery
        "INSERT INTO w0 VALUES (999, 0)",
        "UPDATE w0 SET v = 1 WHERE id = 1; UPDATE w1 SET v = 1 WHERE id = 1",
    };
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
        bool refused = false;
        QueryResult* r = db_session_write(s, outside[i], NULL, &refused);
        CHECK(refused && !r, "refused by the lane: %s", outside[i]);
        db_result_free(r);
    }
    CHECK(num("SELECT SUM(v) FROM ln.w0") == LN_OPS && num("SELECT COUNT(*) FROM ln.w0") == LN_ROWS,
          "refused statements wrote nothing");
    {   // errore nella corsia: chiave duplicata sulla PK, la riga resta com'era
        bool refused = true;
        QueryResult* r = db_session_write(s, "UPDATE w0 SET id = 2 WHERE id = 1", NULL, &refused);
        CHECK(!refused && r && !r->success && num("SELECT COUNT(*) FROM ln.w0 WHERE id IN (1, 2)") == 2,
              "duplicate key in a lane is an error, nothing changed (%s)", r && r->error ? r->error : "-");
        db_result_free(r);
    }
    {   // una transazione aperta in un'altra sessione sulla stessa tabella: la corsia si fa da parte
        DbSession* t = db_session_new();
        CHECK(t && db_session_use(t, "ln", NULL, err, sizeof(err)), "second session");
        enter_wait(t);
        bool g = ok("BEGIN") && ok("UPDATE w1 SET v = v + 100 WHERE id = 1");
        db_session_leave(t);
        bool refused = false;
        QueryResult* r = db_session_write(s, "UPDATE w1 SET v = v + 1 WHERE id = 2", NULL, &refused);
        CHECK(g && refused && !r, "an open transaction sends lane writes the normal way");
        db_result_free(r);
        enter_wait(t);
        ok("ROLLBACK");
        db_session_leave(t);
        db_session_end(t);
    }
    db_session_end(s);

    // le scritture della corsia sopravvivono a un riavvio
    db_shutdown();
    CHECK(db_init("sv_sess_crash"), "restart after the lanes");
    bool kept = true;
    for (int k = 0; k < LN_T; k++) {
        snprintf(sql, sizeof(sql), "SELECT SUM(v) FROM ln.w%d", k);
        if (num(sql) != LN_OPS) kept = false;
    }
    CHECK(kept, "lane writes kept after the restart");

    // P1.25: 4 thread sulla stessa tabella, righe disgiunte (id % 4), 100 000 UPDATE ciascuno: nessuno perso
    bool g = ok("CREATE TABLE ln.same (id INT PRIMARY KEY, v INT)");
    for (int i = 1; i <= LN_SAME_T * 10 && g; i++) {
        snprintf(sql, sizeof(sql), "INSERT INTO ln.same VALUES (%d, 0)", i);
        g = ok(sql);
    }
    CHECK(g, "same-table lane rows");
    LnArg sa[LN_SAME_T];
    for (int k = 0; k < LN_SAME_T; k++) {
        sa[k] = (LnArg){ .k = k, .ops = LN_SAME_OPS, .same = true };
        pthread_create(&th[k], NULL, lane_writer, &sa[k]);
    }
    done = failed = 0;
    for (int k = 0; k < LN_SAME_T; k++) { pthread_join(th[k], NULL); done += sa[k].done; failed += sa[k].failed; }
    CHECK(failed == 0 && done == (long)LN_SAME_T * LN_SAME_OPS, "4 same-table writers: %ld done, %ld failed", done, failed);
    bool sums = true;
    for (int k = 0; k < LN_SAME_T; k++) {
        snprintf(sql, sizeof(sql), "SELECT SUM(v) FROM ln.same WHERE (id - 1) %% %d = %d", LN_SAME_T, k);
        long long v = num(sql);
        if (v != LN_SAME_OPS) { sums = false; printf("  rows %d mod %d: SUM(v) = %lld\n", k, LN_SAME_T, v); }
    }
    CHECK(sums, "same table, disjoint rows: every writer's rows summed to %d", LN_SAME_OPS);
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    if (system("rm -rf sv_sess_test && mkdir -p sv_sess_test") != 0) return 1;
    if (!db_init("sv_sess_test")) return 1;
    reused_root_test();                                   // per primo: nessuna pagina libera di altre prove
    ok("CREATE DATABASE a"); ok("CREATE DATABASE b");
    ok("USE a"); ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)"); ok("INSERT INTO t VALUES (1, 10)");
    ok("USE b"); ok("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    ok("USE a");

    DbSession* s1 = db_session_new();
    DbSession* s2 = db_session_new();
    // database corrente separato
    CHECK(db_session_enter(s1) && !cur()[0], "s1 starts without database");
    CHECK(ok("USE b") && !strcmp(cur(), "b"), "s1 uses b");
    db_session_leave(s1);
    CHECK(!strcmp(cur(), "a"), "default session still on a: %s", cur());
    CHECK(db_session_enter(s2) && ok("USE a") && num("SELECT COUNT(*) FROM t") == 1, "s2 on a");
    db_session_leave(s2);
    CHECK(db_session_enter(s1) && !strcmp(cur(), "b") && num("SELECT COUNT(*) FROM t") == 0, "s1 back on b");
    db_session_leave(s1);
    // il database corrente si segue per nome: eliminato da un'altra sessione, non diventa quello creato dopo
    {
        char nm[64];
        CHECK(ok("CREATE DATABASE zz") && db_session_enter(s1) && ok("USE zz"), "s1 on zz");
        db_session_leave(s1);
        CHECK(ok("DROP DATABASE zz") && ok("CREATE DATABASE yy") && ok("CREATE TABLE yy.w (id INT)"), "zz dropped, yy created");
        db_session_db(s1, nm, sizeof nm);
        CHECK(strcmp(nm, "yy") != 0, "an idle session does not move to yy: '%s'", nm);
        CHECK(db_session_enter(s1) && strcmp(cur(), "yy") != 0 && !ok("SELECT * FROM w"), "s1 does not land on yy: '%s'", cur());
        CHECK(ok("USE b") && !strcmp(cur(), "b"), "s1 back on b after the drop");
        db_session_leave(s1);
        CHECK(ok("DROP DATABASE yy") && !strcmp(cur(), "a"), "default session still on a");
    }

    // AUD-8: lock con nome per sessione (prima GET_LOCK rispondeva sempre 1: nessuna mutua esclusione)
    {
        DbSession* la = db_session_new();
        DbSession* lb = db_session_new();
        CHECK(db_session_enter(la) && num("SELECT GET_LOCK('job', 0)") == 1 && num("SELECT IS_FREE_LOCK('job')") == 0, "la takes job");
        db_session_leave(la);
        CHECK(db_session_enter(lb) && num("SELECT GET_LOCK('JOB', 0)") == 0 && num("SELECT RELEASE_LOCK('job')") == 0 &&
              num("SELECT RELEASE_LOCK('nope') IS NULL") == 1, "lb cannot take or release it");
        db_session_leave(lb);
        GlArg g1 = { lb, "SELECT GET_LOCK('job', 1)", -2, 0 };
        pthread_t gt;
        pthread_create(&gt, NULL, gl_thread, &g1);
        usleep(150 * 1000);
        double t0 = now_ms();
        CHECK(db_session_enter(la) && num("SELECT 1 + 1") == 2, "la works while lb waits");
        db_session_leave(la);
        CHECK(now_ms() - t0 < 500, "the waiting GET_LOCK does not hold the engine (%.0f ms)", now_ms() - t0);
        pthread_join(gt, NULL);
        CHECK(g1.v == 0 && g1.ms >= 900 && g1.ms < 3000, "GET_LOCK('job', 1) times out after a second: %lld in %.0f ms", g1.v, g1.ms);
        GlArg g2 = { lb, "SELECT GET_LOCK('job', 10)", -2, 0 };
        pthread_create(&gt, NULL, gl_thread, &g2);
        usleep(250 * 1000);
        CHECK(db_session_enter(la) && num("SELECT RELEASE_LOCK('job')") == 1, "la releases job");
        db_session_leave(la);
        pthread_join(gt, NULL);
        CHECK(g2.v == 1 && g2.ms < 2000, "the waiting session gets it right after the release: %lld in %.0f ms", g2.v, g2.ms);
        CHECK(db_session_enter(lb) && num("SELECT GET_LOCK('job', 0)") == 1 && num("SELECT GET_LOCK('k2', 0)") == 1 &&
              num("SELECT RELEASE_ALL_LOCKS()") == 3, "re-entrant, RELEASE_ALL_LOCKS counts every hold");
        CHECK(num("SELECT GET_LOCK('job', 0)") == 1, "lb takes job again");
        db_session_leave(lb);
        db_session_end(lb);                                  // fine della sessione: i suoi lock si liberano
        CHECK(db_session_enter(la) && num("SELECT GET_LOCK('job', 0)") == 1, "free again once lb has ended");
        db_session_leave(la);
        db_session_end(la);
    }
    // AUD-6: LAST_INSERT_ID() / FOUND_ROWS() / ROW_COUNT() seguono la sessione, anche ripresa da un altro thread
    // (prima erano del thread: sa vedeva l'id generato da sb, e da un altro thread 0)
    {
        ok("CREATE TABLE ai1 (id INT AUTO_INCREMENT PRIMARY KEY, v INT)");
        ok("CREATE TABLE ai2 (id INT AUTO_INCREMENT PRIMARY KEY, v INT) AUTO_INCREMENT = 100");
        DbSession* sa = db_session_new();
        DbSession* sb = db_session_new();
        CHECK(db_session_enter(sa) && ok("USE a") && ok("INSERT INTO ai1 (v) VALUES (1), (2)"), "sa inserts");
        db_session_leave(sa);
        CHECK(db_session_enter(sb) && ok("USE a") && ok("INSERT INTO ai2 (v) VALUES (1)") &&
              ok("SELECT SQL_CALC_FOUND_ROWS * FROM ai2 WHERE v = 99"), "sb inserts and counts");
        db_session_leave(sb);
        CHECK(db_session_enter(sa), "sa again");
        long long rc = num("SELECT ROW_COUNT()"), li = num("SELECT LAST_INSERT_ID()");
        CHECK(rc == 2 && li == 1, "sa keeps its own ROW_COUNT and LAST_INSERT_ID: %lld %lld", rc, li);
        db_session_leave(sa);
        CHECK(db_session_enter(sb), "sb again");
        long long fr = num("SELECT FOUND_ROWS()"), lb = num("SELECT LAST_INSERT_ID()");
        CHECK(fr == 0 && lb == 100, "sb keeps its own FOUND_ROWS and LAST_INSERT_ID: %lld %lld", fr, lb);
        db_session_leave(sb);
        LiArg la = { sa, -2 };
        pthread_t lt;
        CHECK(pthread_create(&lt, NULL, li_thread, &la) == 0, "thread for the session");
        pthread_join(lt, NULL);
        CHECK(la.v == 1, "sa resumed on another thread keeps LAST_INSERT_ID: %lld", la.v);
        // P4.5: sql_mode è della sessione (WordPress lo cambia sulla sua connessione, le altre restano strict)
        char sm[300] = "";
        CHECK(db_session_enter(sa) && ok("SET SESSION sql_mode = 'NO_ENGINE_SUBSTITUTION'"), "sa sets sql_mode");
        db_session_leave(sa);
        CHECK(db_session_enter(sb) && text("SELECT @@sql_mode", sm, sizeof(sm)) && strstr(sm, "STRICT_TRANS_TABLES"),
              "sb keeps the default sql_mode: %s", sm);
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && text("SELECT @@sql_mode", sm, sizeof(sm)) && !strcmp(sm, "NO_ENGINE_SUBSTITUTION"),
              "sa keeps its sql_mode: %s", sm);
        db_session_leave(sa);
        db_session_end(sa);
        db_session_end(sb);
        ok("DROP TABLE ai1"); ok("DROP TABLE ai2");
    }
    // P1.19: livello di isolamento per sessione. REPEATABLE READ è il predefinito come MySQL / MariaDB (deciso il
    // 2026-12-05): legge la vista della prima lettura e chi scrive non aspetta. READ COMMITTED (chiesto con SET)
    // rilegge il valore confermato da altri; SERIALIZABLE tiene i lock di lettura fino a COMMIT (chi scrive aspetta);
    // SET TRANSACTION senza SESSION vale per una sola transazione
    {
        db_set_lock_wait_timeout(300);
        ok("CREATE TABLE iso (id INT PRIMARY KEY, v INT)");
        ok("INSERT INTO iso VALUES (1, 0)");
        DbSession* sa = db_session_new();
        DbSession* sb = db_session_new();
        char lv[64];
        CHECK(db_session_enter(sa) && ok("USE a") && text("SELECT @@transaction_isolation", lv, sizeof lv) &&
              !strcmp(lv, "REPEATABLE-READ"), "default level is REPEATABLE-READ: %s", lv);
        // il predefinito REPEATABLE READ è una fotografia anche senza un SET esplicito
        CHECK(ok("BEGIN") && num("SELECT v FROM iso WHERE id = 1") == 0, "RR default: first read");
        db_session_leave(sa);
        CHECK(db_session_enter(sb) && ok("USE a") && ok("UPDATE iso SET v = 8 WHERE id = 1"), "RR default: another session commits");
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && num("SELECT v FROM iso WHERE id = 1") == 0 && ok("COMMIT") &&
              num("SELECT v FROM iso WHERE id = 1") == 8, "RR default: the snapshot holds until COMMIT");
        CHECK(ok("SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED") && text("SELECT @@transaction_isolation", lv, sizeof lv) &&
              !strcmp(lv, "READ-COMMITTED"), "SET SESSION ... READ COMMITTED is reported: %s", lv);
        CHECK(ok("BEGIN") && num("SELECT v FROM iso WHERE id = 1") == 8, "RC: first read");
        db_session_leave(sa);
        CHECK(db_session_enter(sb) && ok("USE a") && ok("UPDATE iso SET v = 9 WHERE id = 1"), "RC: another session commits meanwhile");
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && num("SELECT v FROM iso WHERE id = 1") == 9 && ok("COMMIT"), "RC: second read sees the commit");
        CHECK(ok("SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ") && text("SELECT @@transaction_isolation", lv, sizeof lv) &&
              !strcmp(lv, "REPEATABLE-READ"), "SET SESSION ... REPEATABLE READ is reported: %s", lv);
        CHECK(ok("BEGIN") && num("SELECT v FROM iso WHERE id = 1") == 9, "RR: first read");
        db_session_leave(sa);
        CHECK(db_session_enter(sb), "sb enters");
        {
            QueryResult* r = db_execute("UPDATE iso SET v = 1 WHERE id = 1");
            CHECK(r && r->success, "RR: the writer does not wait for the reader (MVCC): %s", r && !r->success ? r->error : "");
            db_result_free(r);
        }
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && num("SELECT v FROM iso WHERE id = 1") == 9 && ok("COMMIT"), "RR: second read is the same");
        CHECK(num("SELECT v FROM iso WHERE id = 1") == 1, "RR: after COMMIT the new value");
        {
            QueryResult* r = db_execute("SET TRANSACTION ISOLATION LEVEL BOGUS");
            CHECK(r && !r->success, "unknown level is a parse error");
            db_result_free(r);
            r = db_execute("SET transaction_isolation = 'BOGUS'");
            CHECK(r && !r->success && strstr(r->error, "can't be set to the value of 'BOGUS'"), "bad value: %s", r ? r->error : "");
            db_result_free(r);
            CHECK(ok("BEGIN"), "begin");
            r = db_execute("SET TRANSACTION ISOLATION LEVEL READ COMMITTED");
            CHECK(r && !r->success && strstr(r->error, "while a transaction is in progress"), "SET TRANSACTION inside a transaction: %s",
                  r ? r->error : "");
            db_result_free(r);
            CHECK(ok("COMMIT"), "commit");
        }
        // una sola transazione SERIALIZABLE, poi di nuovo il livello della sessione (READ COMMITTED)
        CHECK(ok("SET @@session.tx_isolation = 'read-committed'") && text("SELECT @@tx_isolation", lv, sizeof lv) &&
              !strcmp(lv, "READ-COMMITTED"), "SET @@session.tx_isolation: %s", lv);
        CHECK(ok("SET TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ WRITE") && ok("BEGIN") && num("SELECT v FROM iso WHERE id = 1") == 1,
              "one SERIALIZABLE transaction");
        db_session_leave(sa);
        CHECK(db_session_enter(sb), "sb enters");
        {
            QueryResult* r = db_execute("UPDATE iso SET v = 2 WHERE id = 1");
            CHECK(r && !r->success && strstr(r->error, "Lock wait timeout"), "SERIALIZABLE: the writer waits: %s", r ? r->error : "");
            db_result_free(r);
        }
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && ok("COMMIT") && ok("BEGIN") && num("SELECT v FROM iso WHERE id = 1") == 1, "next transaction");
        db_session_leave(sa);
        CHECK(db_session_enter(sb) && ok("UPDATE iso SET v = 3 WHERE id = 1"), "back to READ COMMITTED: the writer does not wait");
        db_session_leave(sb);
        CHECK(db_session_enter(sa) && num("SELECT v FROM iso WHERE id = 1") == 3 && ok("COMMIT"), "RC again");
        // SET GLOBAL: le sessioni nuove, non quella corrente
        CHECK(ok("SET GLOBAL TRANSACTION ISOLATION LEVEL SERIALIZABLE") && text("SELECT @@transaction_isolation", lv, sizeof lv) &&
              !strcmp(lv, "READ-COMMITTED"), "SET GLOBAL leaves the session: %s", lv);
        CHECK(text("SELECT @@global.transaction_isolation", lv, sizeof lv) && !strcmp(lv, "SERIALIZABLE"), "@@global: %s", lv);
        db_session_leave(sa);
        DbSession* sc = db_session_new();
        CHECK(db_session_enter(sc) && text("SELECT @@transaction_isolation", lv, sizeof lv) && !strcmp(lv, "SERIALIZABLE"),
              "a new session gets the global level: %s", lv);
        CHECK(text("SELECT VARIABLE_VALUE FROM information_schema.SESSION_VARIABLES WHERE VARIABLE_NAME = 'transaction_isolation'", lv, sizeof lv) &&
              !strcmp(lv, "SERIALIZABLE"), "information_schema.SESSION_VARIABLES: %s", lv);
        CHECK(ok("SET GLOBAL transaction_isolation = 'REPEATABLE-READ'"), "global back to the default");
        db_session_leave(sc);
        db_session_end(sa); db_session_end(sb); db_session_end(sc);
        ok("DROP TABLE iso");
    }
    // transazione che dura oltre una "richiesta"; le altre sessioni lavorano accanto
    db_set_lock_wait_timeout(300);
    CHECK(db_session_enter(s2) && ok("BEGIN") && ok("INSERT INTO t VALUES (2, 20)") && ok("SAVEPOINT p")
          && ok("INSERT INTO t VALUES (3, 30)"), "s2 begins");
    db_session_leave(s2);
    CHECK(db_session_in_transaction(s2) && !db_session_blocked(), "s2 owns its transaction, nobody is blocked");
    CHECK(db_session_enter(s1) && ok("USE b") && ok("INSERT INTO t VALUES (7, 70)") && num("SELECT COUNT(*) FROM t") == 1,
          "s1 writes another table meanwhile");
    {
        QueryResult* r = db_execute("SELECT COUNT(*) FROM a.t");
        CHECK(r && r->success && !strcmp(r->rows[0].cells[0].value, "1"), "a table written by s2: committed version, no wait (MVCC): %s",
              r && r->success ? r->rows[0].cells[0].value : r ? r->error : "");
        db_result_free(r);
        r = db_execute("SELECT COUNT(*) FROM a.t FOR UPDATE");
        CHECK(r && !r->success && strstr(r->error, "Lock wait timeout"), "SELECT ... FOR UPDATE waits: %s", r ? r->error : "");
        db_result_free(r);
    }
    db_session_leave(s1);
    CHECK(db_session_enter(s2) && ok("ROLLBACK TO p") && num("SELECT COUNT(*) FROM t") == 2, "savepoint kept across requests");
    CHECK(ok("COMMIT"), "commit");
    db_session_leave(s2);
    CHECK(db_session_enter(s1) && num("SELECT COUNT(*) FROM a.t") == 2, "visible to s1 after COMMIT");
    CHECK(ok("DELETE FROM b.t") && num("SELECT COUNT(*) FROM b.t") == 0, "s1 cleans b");
    db_session_leave(s1);
    CHECK(num("SELECT COUNT(*) FROM t") == 2, "committed row visible to the default session");

    // MVCC: chi legge vede la versione confermata mentre un'altra transazione scrive, senza aspettare
    {
        ok("USE a");
        ok("CREATE TABLE m (id INT PRIMARY KEY, name TEXT, n INT)");
        ok("INSERT INTO m VALUES (1, 'uno', 10), (2, 'due', 20), (3, 'tre', 30), (4, 'quattro', 40)");
        DbSession* w = db_session_new();
        DbSession* rd = db_session_new();
        CHECK(db_session_enter(w) && ok("USE a") && ok("BEGIN") && ok("UPDATE m SET n = n + 1 WHERE id = 1") &&
              ok("UPDATE m SET name = 'due due due due due due due due due due due due due' WHERE id = 2") &&
              ok("DELETE FROM m WHERE id = 3") && ok("INSERT INTO m VALUES (5, 'cinque', 50)") &&
              ok("UPDATE m SET n = 99 WHERE id = 5") && ok("UPDATE m SET n = n * 100 WHERE id = 1") &&
              ok("SAVEPOINT x") && ok("DELETE FROM m WHERE id = 4") && ok("ROLLBACK TO x"), "writer changes rows");
        CHECK(num("SELECT COUNT(*) FROM m") == 4 && num("SELECT SUM(n) FROM m") == 1100 + 20 + 40 + 99, "the writer sees its own changes: %lld", num("SELECT SUM(n) FROM m"));
        db_session_leave(w);
        CHECK(db_session_enter(rd) && ok("USE a"), "reader enters");
        CHECK(num("SELECT COUNT(*) FROM m") == 4, "reader: committed row count: %lld", num("SELECT COUNT(*) FROM m"));
        CHECK(num("SELECT SUM(n) FROM m") == 100, "reader: committed values: %lld", num("SELECT SUM(n) FROM m"));
        CHECK(num("SELECT n FROM m WHERE id = 1") == 10, "reader: primary key lookup sees the committed version: %lld", num("SELECT n FROM m WHERE id = 1"));
        CHECK(num("SELECT COUNT(*) FROM m WHERE id = 3") == 1 && num("SELECT COUNT(*) FROM m WHERE id = 5") == 0, "reader: deleted row back, new row hidden");
        {
            QueryResult* r = db_execute("SELECT name FROM m WHERE id = 2");
            CHECK(r && r->success && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "due"), "reader: moved row in its old version: %s",
                  r && r->success && r->num_rows ? r->rows[0].cells[0].value : "?");
            db_result_free(r);
        }
        db_session_leave(rd);
        CHECK(db_session_enter(w) && ok("COMMIT"), "writer commits");
        db_session_leave(w);
        CHECK(db_session_enter(rd) && num("SELECT SUM(n) FROM m") == 1100 + 20 + 40 + 99 && num("SELECT COUNT(*) FROM m WHERE id = 3") == 0,
              "after COMMIT the reader sees the new version: %lld", num("SELECT SUM(n) FROM m"));
        db_session_leave(rd);
        // una transazione annullata non lascia tracce nella versione confermata
        CHECK(db_session_enter(w) && ok("BEGIN") && ok("DELETE FROM m") && num("SELECT COUNT(*) FROM m") == 0, "writer empties the table");
        db_session_leave(w);
        CHECK(db_session_enter(rd) && num("SELECT COUNT(*) FROM m") == 4, "reader still sees 4 rows: %lld", num("SELECT COUNT(*) FROM m"));
        db_session_leave(rd);
        CHECK(db_session_enter(w) && ok("ROLLBACK"), "writer rolls back");
        db_session_leave(w);
        CHECK(num("SELECT COUNT(*) FROM m") == 4, "all rows back");
        ok("DROP TABLE m");
        db_session_end(w);
        db_session_end(rd);
    }

    // ROLLBACK di una sessione sospesa (fine sessione = client sparito)
    CHECK(db_session_enter(s1) && ok("USE a") && ok("BEGIN") && ok("DELETE FROM t"), "s1 deletes in a transaction");
    db_session_leave(s1);
    db_session_end(s1);
    CHECK(!db_session_blocked() && num("SELECT COUNT(*) FROM t") == 2, "ending s1 rolled back its delete");

    // utente per sessione
    ok("CREATE USER u IDENTIFIED BY 'pass1234'");
    ok("GRANT SELECT ON a.* TO u");
    CHECK(db_session_enter(s2) && db_set_user("u") && ok("USE a") && !ok("DELETE FROM t"), "s2 as u");
    db_session_leave(s2);
    CHECK(!db_session_user()[0] && ok("DELETE FROM t WHERE id = 2"), "default session is root again");
    CHECK(db_session_enter(s2) && !strcmp(db_session_user(), "u"), "s2 keeps its user");
    db_session_leave(s2);
    db_session_end(s2);

    // la transazione della sessione predefinita (GUI) non blocca le sessioni che usano altre tabelle
    DbSession* s3 = db_session_new();
    ok("BEGIN");
    ok("INSERT INTO t VALUES (9, 90)");
    CHECK(db_session_enter(s3) && ok("USE b") && ok("INSERT INTO t VALUES (1, 1)"), "a session works beside the GUI transaction");
    db_session_leave(s3);
    ok("ROLLBACK");
    CHECK(num("SELECT COUNT(*) FROM t") == 1 && num("SELECT COUNT(*) FROM b.t") == 1, "GUI rollback undoes only its rows: %lld %lld", num("SELECT COUNT(*) FROM t"), num("SELECT COUNT(*) FROM b.t"));
    db_session_end(s3);

    // deadlock: s4 tiene a.t e vuole b.t, s5 tiene b.t e vuole a.t
    db_set_lock_wait_timeout(10000);
    DbSession* s4 = db_session_new();
    DbSession* s5 = db_session_new();
    CHECK(db_session_enter(s4) && ok("USE a") && ok("BEGIN") && ok("UPDATE t SET v = v + 1"), "s4 locks a.t");
    db_session_leave(s4);
    CHECK(db_session_enter(s5) && ok("USE b") && ok("BEGIN") && ok("UPDATE t SET v = v + 1"), "s5 locks b.t");
    db_session_leave(s5);
    DlArg x = { s4, "UPDATE b.t SET v = v + 10", false, "" }, y = { s5, "UPDATE a.t SET v = v + 10", false, "" };
    pthread_t tx, ty;
    pthread_create(&tx, NULL, dl_thread, &x);
    usleep(50000);
    pthread_create(&ty, NULL, dl_thread, &y);
    pthread_join(tx, NULL);
    pthread_join(ty, NULL);
    CHECK(x.ok != y.ok, "exactly one wins: %d %d (%s / %s)", x.ok, y.ok, x.err, y.err);
    DlArg* loser = x.ok ? &y : &x;
    CHECK(strstr(loser->err, "Deadlock found"), "the other gets a deadlock: %s", loser->err);
    CHECK(!db_session_in_transaction(loser->s), "the loser's transaction was rolled back");
    DbSession* winner = x.ok ? s4 : s5;
    CHECK(db_session_enter(winner) && ok("COMMIT"), "winner commits");
    db_session_leave(winner);
    CHECK(num("SELECT v FROM a.t WHERE id = 1") == (x.ok ? 11 : 20) , "a.t after the deadlock: %lld", num("SELECT v FROM a.t WHERE id = 1"));
    db_session_end(s4);
    db_session_end(s5);

    // P1.7: due sessioni leggono e poi scrivono la stessa tabella: nessun deadlock, confermano entrambe
    {
        db_set_lock_wait_timeout(5000);
        DbSession* ra = db_session_new();
        DbSession* rb = db_session_new();
        CHECK(db_session_enter(ra) && ok("USE a") && ok("BEGIN") && num("SELECT v FROM t WHERE id = 1") >= 0, "A reads t");
        db_session_leave(ra);
        CHECK(db_session_enter(rb) && ok("USE a") && ok("BEGIN") && num("SELECT v FROM t WHERE id = 1") >= 0, "B reads t");
        db_session_leave(rb);
        CHECK(db_session_enter(ra) && ok("UPDATE t SET v = v + 1 WHERE id = 1"), "A writes t after B read it");
        db_session_leave(ra);
        DlArg bw = { rb, "UPDATE t SET v = v + 1 WHERE id = 1", false, "" };
        pthread_t th;
        pthread_create(&th, NULL, dl_thread, &bw);       // B aspetta A (non un deadlock)
        usleep(100 * 1000);
        CHECK(db_session_enter(ra) && ok("COMMIT"), "A commits");
        db_session_leave(ra);
        pthread_join(th, NULL);
        CHECK(bw.ok, "B's write went through after A's commit: %s", bw.err);
        CHECK(db_session_enter(rb) && ok("COMMIT"), "B commits");
        db_session_leave(rb);
        db_session_end(ra);
        db_session_end(rb);
    }
    // P1.7: uno scrittore dietro 8 lettori che si sovrappongono (FOR SHARE) entra in tempo limitato (coda FIFO)
    {
        db_set_lock_wait_timeout(10000);
        atomic_int stop;
        atomic_init(&stop, 0);
        RdArg ra[8];
        pthread_t rt[8];
        for (int i = 0; i < 8; i++) { ra[i] = (RdArg){ db_session_new(), &stop, 0 }; pthread_create(&rt[i], NULL, reader_thread, &ra[i]); }
        usleep(150 * 1000);
        DbSession* wr = db_session_new();
        enter_wait(wr);
        double t0 = now_ms();
        bool wok = ok("UPDATE a.t SET v = v + 1 WHERE id = 1");
        double wms = now_ms() - t0;
        db_session_leave(wr);
        usleep(100 * 1000);
        atomic_store(&stop, 1);
        int rounds = 0;
        for (int i = 0; i < 8; i++) { pthread_join(rt[i], NULL); rounds += ra[i].rounds; db_session_end(ra[i].s); }
        db_session_end(wr);
        CHECK(wok && wms < 2000, "writer behind 8 readers: %s after %.0f ms", wok ? "granted" : "refused", wms);
        if (getenv("SV_VERBOSE")) printf("writer behind 8 readers: %.0f ms\n", wms);
        CHECK(rounds > 8, "readers kept going: %d rounds", rounds);
    }
    // P1.7: chi aspetta un lock dorme (nessun polling): quasi niente CPU in 1 s di attesa
    {
        db_set_lock_wait_timeout(1000);
        DbSession* holder = db_session_new();
        CHECK(db_session_enter(holder) && ok("USE a") && ok("BEGIN") && ok("UPDATE t SET v = v WHERE id = 1"), "holder takes X");
        db_session_leave(holder);
        struct timespec c0, c1;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c0);
        double t0 = now_ms();
        CHECK(!ok("UPDATE a.t SET v = 0 WHERE id = 1"), "the waiter times out");
        double wall = now_ms() - t0;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1);
        double cpu = (c1.tv_sec - c0.tv_sec) * 1e3 + (c1.tv_nsec - c0.tv_nsec) / 1e6;
        CHECK(wall >= 900 && cpu < 60, "idle waiter: %.0f ms CPU in %.0f ms", cpu, wall);
        CHECK(db_session_enter(holder) && ok("ROLLBACK"), "holder rolls back");
        db_session_leave(holder);
        db_session_end(holder);
    }

    // P2.14: la GUI aspetta un lock tenuto da un'altra sessione; Cancel lo interrompe subito (non 30 s)
    {
        db_set_lock_wait_timeout(30000);
        DbSession* holder = db_session_new();
        CHECK(db_session_enter(holder) && ok("USE a") && ok("BEGIN") && ok("UPDATE t SET v = v + 100 WHERE id = 1"),
              "another session holds a write lock on a.t");
        db_session_leave(holder);
        CancelArg ca = { .sql = "UPDATE a.t SET v = 0 WHERE id = 1" };
        atomic_init(&ca.cancel, 0);
        pthread_t th;
        pthread_create(&th, NULL, cancel_thread, &ca);
        usleep(200 * 1000);
        atomic_store(&ca.cancel, 1);
        pthread_join(th, NULL);
        CHECK(!ca.ok && strstr(ca.err, "cancelled") && ca.ms < 2000, "lock wait cancelled after %.0f ms: %s", ca.ms, ca.err);
        CHECK(db_session_enter(holder) && ok("ROLLBACK"), "holder rolls back");
        db_session_leave(holder);
        db_session_end(holder);
        CHECK(ok("UPDATE a.t SET v = v WHERE id = 1"), "the table is usable afterwards");
    }

    {   // diario degli indici con due sessioni: l'indice costruito dentro la transazione di x1 (con la sua riga non
        // confermata) va scartato dal ROLLBACK di x1 anche se nel frattempo x2 ha aperto la sua transazione
        CHECK(ok("CREATE DATABASE ijd") && ok("USE ijd") && ok("CREATE TABLE ia (id INT PRIMARY KEY, v INT)") &&
              ok("CREATE TABLE ib (id INT PRIMARY KEY, v INT)") && ok("INSERT INTO ia VALUES (1, 1)") && ok("INSERT INTO ib VALUES (1, 1)"),
              "setup index journal tables");
        DbSession* x1 = db_session_new();
        DbSession* x2 = db_session_new();
        CHECK(db_session_enter(x1) && ok("USE ijd") && ok("BEGIN") && ok("INSERT INTO ia VALUES (100, 1)") &&
              num("SELECT COUNT(*) FROM ia WHERE id = 100") == 1, "x1: insert and lookup (index built inside the transaction)");
        db_session_leave(x1);
        CHECK(db_session_enter(x2) && ok("USE ijd") && ok("BEGIN") && ok("INSERT INTO ib VALUES (200, 2)"), "x2 opens its transaction");
        db_session_leave(x2);
        CHECK(db_session_enter(x1) && ok("ROLLBACK"), "x1 rolls back");
        db_session_leave(x1);
        CHECK(db_session_enter(x2) && ok("ROLLBACK"), "x2 rolls back");
        db_session_leave(x2);
        db_session_end(x1);
        db_session_end(x2);
        CHECK(ok("USE ijd") && num("SELECT COUNT(*) FROM ia WHERE id = 100") == 0 && ok("INSERT INTO ia VALUES (100, 3)") &&
              num("SELECT v FROM ia WHERE id = 100") == 3, "no stale key of x1 left in the index");
        CHECK(num("SELECT COUNT(*) FROM ib WHERE id = 200") == 0 && ok("INSERT INTO ib VALUES (200, 4)"), "x2's rollback undone in its index");
    }

    {
        for (int i = 0; i < 40; i++) { char q[64]; snprintf(q, sizeof q, "CREATE DATABASE cd%d", i); db_result_free(db_execute(q)); }
        ok("USE a");
        pthread_t r1, r2;
        pthread_create(&r1, NULL, cd_reader, NULL);
        pthread_create(&r2, NULL, cd_ddl, NULL);
        pthread_join(r2, NULL);
        pthread_join(r1, NULL);
        const char* cd = db_current_database();
        CHECK(cd && !strcmp(cd, "a"), "current database unchanged by concurrent DDL: %s", cd ? cd : "(none)");
    }

    // ── P1.18: lock per riga. Prima ogni scrittura prendeva la tabella intera (X) fino al COMMIT: due transazioni
    // che toccavano righe diverse della stessa tabella si mettevano in fila (1205 dopo l'attesa) ──
    {
        ok("USE a");
        ok("CREATE TABLE r (id INT PRIMARY KEY, v INT)");
        ok("INSERT INTO r SELECT g.n, 0 FROM GENERATE_SERIES(1, 20) AS g(n)");
        db_set_lock_wait_timeout(2000);
        DbSession* ra = db_session_new();
        DbSession* rb = db_session_new();
        int rs0 = db_row_lock_statements();
        // righe diverse: B non aspetta A
        CHECK(db_session_enter(ra) && ok("USE a") && ok("BEGIN") && ok("UPDATE r SET v = 1 WHERE id = 1"), "A updates row 1");
        db_session_leave(ra);
        double t0 = now_ms();
        CHECK(db_session_enter(rb) && ok("USE a") && ok("BEGIN") && ok("UPDATE r SET v = 2 WHERE id = 2"), "B updates row 2 beside A");
        double tb = now_ms() - t0;
        CHECK(tb < 100, "B did not wait for A (%.1f ms)", tb);
        CHECK(db_row_lock_statements() - rs0 >= 2, "row locks used: %d statements", db_row_lock_statements() - rs0);
        CHECK(ok("INSERT INTO r VALUES (50, 5)") && ok("DELETE FROM r WHERE id = 20"), "B inserts and deletes beside A");
        CHECK(ok("COMMIT"), "B commits while A is open");
        db_session_leave(rb);
        CHECK(db_session_enter(ra) && num("SELECT v FROM r WHERE id = 2") == 2 && num("SELECT v FROM r WHERE id = 1") == 1, "A sees B's commit and its own row");
        CHECK(ok("COMMIT"), "A commits");
        db_session_leave(ra);
        CHECK(num("SELECT SUM(v) FROM a.r") == 1 + 2 + 5 && num("SELECT COUNT(*) FROM a.r") == 20, "both committed: %lld", num("SELECT SUM(v) FROM a.r"));

        // stessa riga: B aspetta il COMMIT di A
        CHECK(db_session_enter(ra) && ok("BEGIN") && ok("UPDATE r SET v = 30 WHERE id = 3"), "A updates row 3");
        db_session_leave(ra);
        DlArg w = { rb, "UPDATE a.r SET v = v + 1 WHERE id = 3", false, "" };
        pthread_t tw;
        pthread_create(&tw, NULL, dl_thread, &w);
        usleep(150000);
        CHECK(!w.ok && !w.err[0], "B waits for row 3");
        CHECK(db_session_enter(ra) && ok("COMMIT"), "A commits row 3");
        db_session_leave(ra);
        pthread_join(tw, NULL);
        CHECK(w.ok && num("SELECT v FROM a.r WHERE id = 3") == 31, "B continued after A: %s %lld", w.err, num("SELECT v FROM a.r WHERE id = 3"));

        // righe incrociate: deadlock (1213) per una delle due
        CHECK(db_session_enter(ra) && ok("BEGIN") && ok("UPDATE r SET v = 4 WHERE id = 4"), "A row 4");
        db_session_leave(ra);
        CHECK(db_session_enter(rb) && ok("BEGIN") && ok("UPDATE r SET v = 5 WHERE id = 5"), "B row 5");
        db_session_leave(rb);
        DlArg da = { ra, "UPDATE a.r SET v = 44 WHERE id = 5", false, "" }, dbb = { rb, "UPDATE a.r SET v = 55 WHERE id = 4", false, "" };
        pthread_t t1, t2;
        pthread_create(&t1, NULL, dl_thread, &da);
        usleep(50000);
        pthread_create(&t2, NULL, dl_thread, &dbb);
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        CHECK(da.ok != dbb.ok && strstr(da.ok ? dbb.err : da.err, "Deadlock"), "crossed rows: one deadlock: [%s] [%s]", da.err, dbb.err);
        DbSession* win = da.ok ? ra : rb;
        CHECK(db_session_enter(win) && ok("COMMIT"), "the winner commits");
        db_session_leave(win);

        // la stessa chiave di un INSERT non confermato: si aspetta il suo esito
        CHECK(db_session_enter(ra) && ok("BEGIN") && ok("INSERT INTO r VALUES (100, 1)"), "A inserts key 100");
        db_session_leave(ra);
        DlArg ins = { rb, "INSERT INTO a.r VALUES (100, 2)", false, "" };
        pthread_create(&tw, NULL, dl_thread, &ins);
        usleep(150000);
        CHECK(!ins.ok && !ins.err[0], "B waits for the uncommitted key");
        CHECK(db_session_enter(ra) && ok("ROLLBACK"), "A rolls back");
        db_session_leave(ra);
        pthread_join(tw, NULL);
        CHECK(ins.ok && num("SELECT v FROM a.r WHERE id = 100") == 2, "B's insert went in after A's rollback: %s", ins.err);

        // lettori con due scrittori: la versione confermata (le modifiche di entrambi tolte), ognuno vede le sue
        ok("UPDATE a.r SET v = 0 WHERE id IN (6, 7)");
        CHECK(db_session_enter(ra) && ok("BEGIN") && ok("UPDATE r SET v = 66 WHERE id = 6"), "A row 6");
        db_session_leave(ra);
        CHECK(db_session_enter(rb) && ok("BEGIN") && ok("UPDATE r SET v = 77 WHERE id = 7") && ok("INSERT INTO r VALUES (101, 1)") &&
              ok("DELETE FROM r WHERE id = 8"), "B rows 7, 101, 8");
        CHECK(num("SELECT SUM(v) FROM r WHERE id IN (6, 7)") == 77 && num("SELECT COUNT(*) FROM r WHERE id IN (8, 101)") == 1, "B sees its rows, not A's");
        db_session_leave(rb);
        CHECK(num("SELECT SUM(v) FROM a.r WHERE id IN (6, 7)") == 0 && num("SELECT COUNT(*) FROM a.r WHERE id IN (8, 101)") == 1 &&
              num("SELECT COUNT(*) FROM a.r WHERE id = 8") == 1, "a reader sees neither: %lld", num("SELECT SUM(v) FROM a.r WHERE id IN (6, 7)"));
        CHECK(db_session_enter(ra) && num("SELECT SUM(v) FROM r WHERE id IN (6, 7)") == 66 && ok("ROLLBACK"), "A sees its row, then rolls back");
        db_session_leave(ra);
        CHECK(db_session_enter(rb) && ok("COMMIT"), "B commits");
        db_session_leave(rb);
        CHECK(num("SELECT SUM(v) FROM a.r WHERE id IN (6, 7)") == 77 && num("SELECT COUNT(*) FROM a.r WHERE id IN (8, 101)") == 1 &&
              num("SELECT COUNT(*) FROM a.r WHERE id = 101") == 1, "final: A's change gone, B's kept");

        // il ROLLBACK di A rimette le sue righe anche se B ha riempito le stesse pagine nel frattempo
        ok("CREATE TABLE rp (id INT PRIMARY KEY, s VARCHAR(400))");
        for (int i = 1; i <= 60; i++) { char q[600]; snprintf(q, sizeof q, "INSERT INTO a.rp VALUES (%d, REPEAT('a', %d))", i, 100 + i); ok(q); }
        long long len0 = num("SELECT SUM(LENGTH(s)) FROM a.rp");
        CHECK(db_session_enter(ra) && ok("BEGIN"), "A begins on rp");
        for (int i = 1; i <= 60; i += 3) { char q[96]; snprintf(q, sizeof q, "DELETE FROM rp WHERE id = %d", i); ok(q); }
        for (int i = 2; i <= 60; i += 3) { char q[96]; snprintf(q, sizeof q, "UPDATE rp SET s = 'x' WHERE id = %d", i); ok(q); }
        db_session_leave(ra);
        CHECK(db_session_enter(rb) && ok("BEGIN"), "B begins on rp");
        bool bok = true;
        for (int i = 1000; i < 1150; i++) { char q[600]; snprintf(q, sizeof q, "INSERT INTO rp VALUES (%d, REPEAT('b', 390))", i); bok = ok(q) && bok; }
        for (int i = 3; i <= 60; i += 3) { char q[96]; snprintf(q, sizeof q, "UPDATE rp SET s = REPEAT('c', 400) WHERE id = %d", i); bok = ok(q) && bok; }
        CHECK(bok && ok("COMMIT"), "B fills the pages and grows rows next to A's, then commits");
        db_session_leave(rb);
        CHECK(db_session_enter(ra) && ok("ROLLBACK"), "A rolls back");
        db_session_leave(ra);
        long long want = len0;
        for (int i = 3; i <= 60; i += 3) want += 400 - (100 + i);
        want += 150 * 390;
        CHECK(num("SELECT COUNT(*) FROM a.rp") == 210 && num("SELECT SUM(LENGTH(s)) FROM a.rp") == want,
              "all of A's rows back, B's kept: %lld rows, %lld bytes (want %lld)", num("SELECT COUNT(*) FROM a.rp"), num("SELECT SUM(LENGTH(s)) FROM a.rp"), want);
        CHECK(num("SELECT COUNT(*) FROM a.rp WHERE s LIKE 'a%'") == 60 - 20, "A's rows have their old text: %lld", num("SELECT COUNT(*) FROM a.rp WHERE s LIKE 'a%'"));

        // la stessa protezione con più pagine di quante ne tenga all'inizio la tabella delle pagine (32), e di nuovo dopo
        // la fine di quella transazione, che libera la tabella cresciuta
        ok("CREATE TABLE rw (id INT PRIMARY KEY, s VARCHAR(400))");
        ok("BEGIN");
        for (int i = 1; i <= 900; i++) { char q[96]; snprintf(q, sizeof q, "INSERT INTO a.rw VALUES (%d, REPEAT('a', 390))", i); ok(q); }
        CHECK(ok("COMMIT") && num("SELECT COUNT(*) FROM a.rw") == 900, "900 wide rows");
        for (int round = 1; round <= 2; round++) {
            bool aok = db_session_enter(ra) && ok("BEGIN");
            for (int i = 1; i <= 900; i += 9) { char q[96]; snprintf(q, sizeof q, "DELETE FROM rw WHERE id = %d", i); aok = ok(q) && aok; }
            CHECK(aok, "round %d: A deletes one row in every page", round);
            db_session_leave(ra);
            bok = db_session_enter(rb) && ok("BEGIN");
            for (int i = 0; i < 150; i++) { char q[96]; snprintf(q, sizeof q, "INSERT INTO rw VALUES (%d, REPEAT('b', 390))", round * 1000 + i); bok = ok(q) && bok; }
            CHECK(bok && ok("COMMIT"), "round %d: B inserts rows as wide as A's", round);
            db_session_leave(rb);
            CHECK(sok(ra, "ROLLBACK"), "round %d: A rolls back", round);
            CHECK(num("SELECT COUNT(*) FROM a.rw WHERE s = REPEAT('a', 390)") == 900 && num("SELECT SUM(id) FROM a.rw WHERE id <= 900") == 405450 &&
                  num("SELECT COUNT(*) FROM a.rw WHERE s = REPEAT('b', 390)") == 150 * round,
                  "round %d: all of A's rows back, B's kept: %lld and %lld", round, num("SELECT COUNT(*) FROM a.rw WHERE id <= 900"),
                  num("SELECT COUNT(*) FROM a.rw WHERE id > 900"));
        }
        ok("DROP TABLE a.rw");

        // SELECT ... FOR UPDATE per chiave primaria: lock della riga (prima S sulla tabella: due carrelli su prodotti diversi
        // convertivano S -> X all'UPDATE e uno finiva in deadlock)
        {
            ok("CREATE TABLE prod (id INT PRIMARY KEY, stock INT)");
            ok("INSERT INTO a.prod VALUES (1, 10), (2, 10), (3, 10)");
            CHECK(db_session_enter(ra) && ok("BEGIN") && num("SELECT stock FROM prod WHERE id = 1 FOR UPDATE") == 10, "A locks product 1");
            db_session_leave(ra);
            double tu = now_ms();
            CHECK(db_session_enter(rb) && ok("BEGIN") && num("SELECT stock FROM prod WHERE id = 2 FOR UPDATE") == 10 && now_ms() - tu < 100,
                  "B locks product 2 without waiting");
            CHECK(ok("UPDATE prod SET stock = stock - 1 WHERE id = 2") && ok("COMMIT"), "B updates and commits (no deadlock)");
            db_session_leave(rb);
            CHECK(db_session_enter(ra) && ok("UPDATE prod SET stock = stock - 1 WHERE id = 1") && ok("COMMIT"), "A updates and commits");
            db_session_leave(ra);
            CHECK(num("SELECT SUM(stock) FROM a.prod") == 28, "both decrements kept");
            // la stessa riga: B aspetta
            CHECK(db_session_enter(ra) && ok("BEGIN") && num("SELECT stock FROM prod WHERE id = 3 FOR UPDATE") == 10, "A locks product 3");
            db_session_leave(ra);
            DlArg fu = { rb, "SELECT stock FROM a.prod WHERE id = 3 FOR UPDATE", false, "" };
            pthread_t tf2;
            pthread_create(&tf2, NULL, dl_thread, &fu);
            usleep(150000);
            CHECK(!fu.ok && !fu.err[0], "B waits for the same product");
            CHECK(db_session_enter(ra) && ok("UPDATE prod SET stock = 0 WHERE id = 3") && ok("COMMIT"), "A commits");
            db_session_leave(ra);
            pthread_join(tf2, NULL);
            CHECK(fu.ok, "B continues after A: %s", fu.err);
            // FOR SHARE da due transazioni insieme
            CHECK(db_session_enter(ra) && ok("BEGIN") && num("SELECT stock FROM prod WHERE id = 1 FOR SHARE") == 9, "A reads product 1 FOR SHARE");
            db_session_leave(ra);
            tu = now_ms();
            CHECK(db_session_enter(rb) && ok("BEGIN") && num("SELECT stock FROM prod WHERE id = 1 FOR SHARE") == 9 && now_ms() - tu < 100,
                  "B reads it FOR SHARE too");
            CHECK(ok("COMMIT"), "B commits");
            db_session_leave(rb);
            CHECK(db_session_enter(ra) && ok("COMMIT"), "A commits");
            db_session_leave(ra);
            ok("DROP TABLE a.prod");
        }

        // chiavi esterne: INSERT in una tabella figlia per righe (IS sul padre + S sulla chiave riferita)
        {
            ok("CREATE TABLE fp (id INT PRIMARY KEY, n VARCHAR(10))");
            ok("CREATE TABLE fc (id INT PRIMARY KEY, pid INT REFERENCES fp(id))");
            ok("INSERT INTO a.fp VALUES (1, 'a'), (2, 'b')");
            int r0 = db_row_lock_statements();
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("INSERT INTO fc VALUES (1, 1)"), "A inserts a child");
            db_session_leave(ra);
            double tf = now_ms();
            CHECK(db_session_enter(rb) && ok("BEGIN") && ok("INSERT INTO fc VALUES (2, 2)"), "B inserts another child beside A");
            CHECK(now_ms() - tf < 100 && db_row_lock_statements() - r0 >= 2, "no wait, row locks used (%d)", db_row_lock_statements() - r0);
            CHECK(ok("COMMIT"), "B commits");
            db_session_leave(rb);
            CHECK(db_session_enter(ra) && ok("COMMIT"), "A commits");
            db_session_leave(ra);
            // un padre non confermato: il figlio aspetta il suo esito (confermato: entra; annullato: errore di chiave esterna)
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("INSERT INTO fp VALUES (10, 'x')"), "A inserts parent 10");
            db_session_leave(ra);
            DlArg wc = { rb, "INSERT INTO a.fc VALUES (3, 10)", false, "" };
            pthread_t tc;
            pthread_create(&tc, NULL, dl_thread, &wc);
            usleep(150000);
            CHECK(!wc.ok && !wc.err[0], "the child waits for the uncommitted parent");
            CHECK(db_session_enter(ra) && ok("COMMIT"), "A commits the parent");
            db_session_leave(ra);
            pthread_join(tc, NULL);
            CHECK(wc.ok, "the child goes in after the parent's COMMIT: %s", wc.err);
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("INSERT INTO fp VALUES (11, 'y')"), "A inserts parent 11");
            db_session_leave(ra);
            DlArg wr = { rb, "INSERT INTO a.fc VALUES (4, 11)", false, "" };
            pthread_create(&tc, NULL, dl_thread, &wr);
            usleep(150000);
            CHECK(db_session_enter(ra) && ok("ROLLBACK"), "A rolls the parent back");
            db_session_leave(ra);
            pthread_join(tc, NULL);
            CHECK(!wr.ok && (strstr(wr.err, "oreign") || strstr(wr.err, "FOREIGN")), "the child is refused after the parent's ROLLBACK: %s", wr.err);
            // un padre cancellato da una transazione aperta (lock della tabella: è riferita): il figlio aspetta
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("DELETE FROM fc WHERE pid = 2") && ok("DELETE FROM fp WHERE id = 2"), "A deletes parent 2");
            db_session_leave(ra);
            DlArg wd = { rb, "INSERT INTO a.fc VALUES (5, 2)", false, "" };
            pthread_create(&tc, NULL, dl_thread, &wd);
            usleep(150000);
            CHECK(!wd.ok && !wd.err[0], "the child waits while the parent is being deleted");
            CHECK(db_session_enter(ra) && ok("ROLLBACK"), "A rolls back");
            db_session_leave(ra);
            pthread_join(tc, NULL);
            CHECK(wd.ok, "the child goes in after the rollback: %s", wd.err);
            CHECK(num("SELECT COUNT(*) FROM a.fc") == 4 && num("SELECT COUNT(*) FROM a.fp") == 3, "children and parents consistent");
            // tabella che riferisce se stessa: DELETE resta col lock della tabella (CASCADE / RESTRICT leggono altre righe)
            ok("CREATE TABLE se (id INT PRIMARY KEY, boss INT REFERENCES se(id))");
            ok("INSERT INTO a.se VALUES (1, NULL), (2, 1)");
            int r1 = db_row_lock_statements();
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("DELETE FROM se WHERE id = 2") && db_row_lock_statements() == r1,
                  "self-referencing DELETE takes the table lock");
            CHECK(ok("ROLLBACK"), "rollback");
            db_session_leave(ra);
            ok("DROP TABLE a.se"); ok("DROP TABLE a.fc"); ok("DROP TABLE a.fp");
        }

        // la versione confermata con gli indici: ricerche per chiave su una tabella grande con una transazione aperta
        // (prima: scansione intera per ogni ricerca)
        {
            ok("CREATE TABLE big (id INT PRIMARY KEY, k INT, s VARCHAR(200))");
            ok("INSERT INTO a.big SELECT g.n, g.n, 'x' FROM GENERATE_SERIES(1, 60000) AS g(n)");
            ok("CREATE INDEX big_k ON a.big (k)");
            CHECK(num("SELECT id FROM a.big WHERE k = 10") == 10 && num("SELECT k FROM a.big WHERE id = 7") == 7, "indexes built");
            // A (lock della tabella: UPDATE con scansione) cambia la chiave di 10, sposta 11 (riga più lunga),
            // cancella 20, inserisce 70000
            CHECK(db_session_enter(ra) && ok("BEGIN") && ok("UPDATE big SET k = 999999 WHERE k = 10 OR s = 'nessuno'") &&
                  ok("UPDATE big SET s = REPEAT('y', 190) WHERE k = 11 OR s = 'nessuno'") && ok("DELETE FROM big WHERE k = 20 OR s = 'nessuno'") &&
                  ok("INSERT INTO big VALUES (70000, 70000, 'new')"), "A changes big");
            db_session_leave(ra);
            double tk0 = now_ms();
            CHECK(num("SELECT id FROM a.big WHERE k = 10") == 10, "committed key found through the index");
            CHECK(num("SELECT COUNT(*) FROM a.big WHERE k = 999999") == 0, "the uncommitted key is not seen");
            CHECK(num("SELECT LENGTH(s) FROM a.big WHERE k = 11") == 1, "a moved row in its committed version");
            CHECK(num("SELECT id FROM a.big WHERE k = 20") == 20 && num("SELECT id FROM a.big WHERE id = 20") == 20, "a deleted row is still there");
            CHECK(num("SELECT COUNT(*) FROM a.big WHERE id = 70000") == 0 && num("SELECT COUNT(*) FROM a.big WHERE k = 70000") == 0, "the new row is not");
            long long sum = 0;
            for (int i = 0; i < 200; i++) { char q[96]; snprintf(q, sizeof q, "SELECT k FROM a.big WHERE id = %d", 100 + i * 7); sum += num(q); }
            double tl = now_ms() - tk0;
            long long wk = 0;
            for (int i = 0; i < 200; i++) wk += 100 + i * 7;
            CHECK(sum == wk, "200 key lookups beside an open transaction: %lld", sum);
            printf("committed-version key lookups on 60 000 rows: 207 in %.0f ms\n", tl);
            CHECK(tl < 2000, "key lookups use the index (%.0f ms for 207)", tl);
            CHECK(db_session_enter(ra) && ok("ROLLBACK"), "A rolls back");
            db_session_leave(ra);
            CHECK(num("SELECT COUNT(*) FROM a.big") == 60000 && num("SELECT id FROM a.big WHERE k = 10") == 10, "big restored");
            ok("DROP TABLE a.big");
        }

        // stress: 6 sessioni trasferiscono importi fra 40 conti (COMMIT, ROLLBACK, deadlock), 2 lettori controllano
        // che la somma confermata sia sempre la stessa; poi un riavvio
        ok("CREATE TABLE acc (id INT PRIMARY KEY, bal INT)");
        ok("INSERT INTO a.acc SELECT g.n, 1000 FROM GENERATE_SERIES(1, 40) AS g(n)");
        db_set_lock_wait_timeout(3000);
        atomic_int stop = 0;
        enum { NX = 6 };
        XferArg xa[NX];
        SumArg sa2[2];
        pthread_t xt[NX], st2[2];
        for (int i = 0; i < NX; i++) { memset(&xa[i], 0, sizeof xa[i]); xa[i].tid = i; xa[i].stop = &stop; pthread_create(&xt[i], NULL, xfer_thread, &xa[i]); }
        for (int i = 0; i < 2; i++) { sa2[i] = (SumArg){ &stop, 40000, 0, 0, 0 }; pthread_create(&st2[i], NULL, sum_thread, &sa2[i]); }
        usleep(1500 * 1000);
        atomic_store(&stop, 1);
        for (int i = 0; i < NX; i++) pthread_join(xt[i], NULL);
        for (int i = 0; i < 2; i++) pthread_join(st2[i], NULL);
        int commits = 0, rollbacks = 0, deadlocks = 0, errors = 0, reads = 0, bad = 0;
        for (int i = 0; i < NX; i++) { commits += xa[i].commits; rollbacks += xa[i].rollbacks; deadlocks += xa[i].deadlocks; errors += xa[i].errors; }
        for (int i = 0; i < 2; i++) { reads += sa2[i].reads; bad += sa2[i].bad; }
        printf("row-lock stress: %d commits, %d rollbacks, %d deadlocks / timeouts, %d errors; %d consistent reads\n",
               commits, rollbacks, deadlocks, errors, reads);
        CHECK(errors == 0, "no unexpected errors: %s", xa[0].err[0] ? xa[0].err : xa[1].err[0] ? xa[1].err : xa[2].err);
        CHECK(commits > 50 && rollbacks > 5, "the stress did work: %d commits, %d rollbacks", commits, rollbacks);
        CHECK(reads > 20 && bad == 0, "every read saw a consistent total: %d bad of %d (saw %lld)", bad, reads, sa2[0].seen ? sa2[0].seen : sa2[1].seen);
        CHECK(num("SELECT SUM(bal) FROM a.acc") == 40000 && num("SELECT COUNT(*) FROM a.acc") == 40, "money kept: %lld", num("SELECT SUM(bal) FROM a.acc"));
        // stress dei valori UNIQUE (DELETE per righe + lock sui valori tolti)
        ok("CREATE TABLE uqs (id INT PRIMARY KEY, code VARCHAR(10) UNIQUE)");
        ok("INSERT INTO a.uqs SELECT g.n, CONCAT('c', g.n) FROM GENERATE_SERIES(1, 25) AS g(n)");
        int ur0 = db_row_lock_statements();
        atomic_store(&stop, 0);
        XferArg ua[NX];
        for (int i = 0; i < NX; i++) { memset(&ua[i], 0, sizeof ua[i]); ua[i].tid = i; ua[i].stop = &stop; pthread_create(&xt[i], NULL, uq_thread, &ua[i]); }
        usleep(1500 * 1000);
        atomic_store(&stop, 1);
        for (int i = 0; i < NX; i++) pthread_join(xt[i], NULL);
        int uc = 0, ur = 0, uw = 0, ue = 0;
        for (int i = 0; i < NX; i++) { uc += ua[i].commits; ur += ua[i].rollbacks; uw += ua[i].deadlocks; ue += ua[i].errors; }
        printf("unique stress: %d commits, %d rollbacks, %d duplicates / waits, %d errors, %d row-locked statements\n",
               uc, ur, uw, ue, db_row_lock_statements() - ur0);
        CHECK(ue == 0, "unique stress: no unexpected errors: %s", ua[0].err[0] ? ua[0].err : ua[1].err);
        CHECK(uc > 10 && ur > 3 && db_row_lock_statements() - ur0 > 50, "unique stress did work: %d commits, %d rollbacks", uc, ur);
        CHECK(num("SELECT COUNT(*) - COUNT(DISTINCT code) FROM a.uqs") == 0, "no duplicate UNIQUE value after the stress: %lld",
              num("SELECT COUNT(*) - COUNT(DISTINCT code) FROM a.uqs"));
        CHECK(num("SELECT COUNT(*) FROM a.uqs u WHERE (SELECT COUNT(*) FROM a.uqs v WHERE v.code = u.code) <> 1") == 0, "index and rows agree");
        db_session_end(ra);
        db_session_end(rb);
        db_shutdown();
        CHECK(db_init("sv_sess_test") && ok("USE a"), "restart after the stress");
        CHECK(num("SELECT SUM(bal) FROM acc") == 40000 && num("SELECT COUNT(*) FROM acc") == 40 && num("SELECT COUNT(*) FROM rp") == 210,
              "the same data after a restart: %lld", num("SELECT SUM(bal) FROM acc"));
        db_set_lock_wait_timeout(300);
    }

    db_shutdown();
    if (system("rm -rf sv_sess_test")) {}

    free_yield_test();

    // crash con più transazioni aperte insieme: al riavvio restano solo quelle confermate
    if (system("rm -rf sv_sess_crash && mkdir -p sv_sess_crash") != 0) return 1;
    pid_t pid = fork();
    if (pid == 0) {
        if (!db_init("sv_sess_crash")) _exit(2);
        ok("CREATE DATABASE c"); ok("USE c");
        ok("CREATE TABLE a (id INT PRIMARY KEY, v TEXT)"); ok("CREATE TABLE b (id INT PRIMARY KEY, v TEXT)");
        ok("CREATE TABLE d (id INT PRIMARY KEY, v TEXT)");
        ok("INSERT INTO a VALUES (1, 'base')");
        ok("CREATE TABLE e (id INT PRIMARY KEY, v VARCHAR(300))");
        for (int i = 1; i <= 30; i++) { char q[128]; snprintf(q, sizeof q, "INSERT INTO e VALUES (%d, REPEAT('e', %d))", i, 200 + i); ok(q); }
        DbSession* x1 = db_session_new();
        DbSession* x2 = db_session_new();
        DbSession* x3 = db_session_new();
        db_session_enter(x1); ok("USE c"); ok("BEGIN"); ok("INSERT INTO a VALUES (2, 'x1')"); ok("UPDATE a SET v = 'x1' WHERE id = 1"); db_session_leave(x1);
        db_session_enter(x2); ok("USE c"); ok("BEGIN"); ok("INSERT INTO b VALUES (1, 'x2')"); db_session_leave(x2);
        db_session_enter(x3); ok("USE c"); ok("BEGIN"); ok("INSERT INTO d VALUES (1, 'x3')"); ok("SAVEPOINT s");
        ok("INSERT INTO d VALUES (2, 'gone')"); ok("ROLLBACK TO s"); ok("INSERT INTO d VALUES (3, 'x3')"); db_session_leave(x3);
        db_session_enter(x1); ok("INSERT INTO a VALUES (3, 'x1')"); db_session_leave(x1);
        db_session_enter(x2); ok("INSERT INTO b VALUES (2, 'x2')"); ok("COMMIT"); db_session_leave(x2);
        db_session_enter(x3); ok("COMMIT"); db_session_leave(x3);
        // P1.18: due transazioni intrecciate sulla stessa tabella (lock per riga): x4 confermata, x5 aperta
        DbSession* x4 = db_session_new();
        DbSession* x5 = db_session_new();
        db_session_enter(x5); ok("USE c"); ok("BEGIN"); ok("UPDATE e SET v = 'x5' WHERE id = 1"); ok("DELETE FROM e WHERE id = 2");
        ok("INSERT INTO e VALUES (50, 'x5')"); db_session_leave(x5);
        db_session_enter(x4); ok("USE c"); ok("BEGIN"); ok("UPDATE e SET v = REPEAT('f', 290) WHERE id = 3");
        ok("INSERT INTO e VALUES (60, REPEAT('g', 280))"); ok("DELETE FROM e WHERE id = 4"); db_session_leave(x4);
        db_session_enter(x5); ok("UPDATE e SET v = 'x5' WHERE id = 5"); db_session_leave(x5);
        db_session_enter(x4); ok("COMMIT"); db_session_leave(x4);
        db_session_enter(x5); ok("DELETE FROM e WHERE id = 6"); db_session_leave(x5);
        _exit(0);                                    // x1 aperta: niente COMMIT né db_shutdown
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "crashing process ran");
    CHECK(db_init("sv_sess_crash") && ok("USE c"), "recovery with several transactions");
    CHECK(num("SELECT COUNT(*) FROM a") == 1, "open transaction undone: %lld rows", num("SELECT COUNT(*) FROM a"));
    {
        QueryResult* r = db_execute("SELECT v FROM a WHERE id = 1");
        CHECK(r && r->success && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "base"), "its update undone too");
        db_result_free(r);
    }
    CHECK(num("SELECT COUNT(*) FROM b") == 2, "committed transaction kept: %lld", num("SELECT COUNT(*) FROM b"));
    CHECK(num("SELECT COUNT(*) FROM d") == 2 && num("SELECT COUNT(*) FROM d WHERE id = 2") == 0, "ROLLBACK TO inside a committed transaction respected");
    {   // P1.18: x5 (aperta) annullata riga per riga, x4 (confermata) intatta, sulle stesse pagine
        long long want = 0;
        for (int i = 1; i <= 30; i++) if (i != 3 && i != 4) want += 200 + i;
        want += 290 + 280;
        CHECK(num("SELECT COUNT(*) FROM e") == 30 && num("SELECT COUNT(*) FROM e WHERE id IN (50)") == 0 &&
              num("SELECT COUNT(*) FROM e WHERE id IN (2, 6, 60)") == 3 && num("SELECT COUNT(*) FROM e WHERE id = 4") == 0,
              "interleaved transactions on one table after a crash: %lld rows", num("SELECT COUNT(*) FROM e"));
        CHECK(num("SELECT SUM(LENGTH(v)) FROM e") == want && num("SELECT COUNT(*) FROM e WHERE v = 'x5'") == 0,
              "x5's updates undone, x4's kept: %lld bytes (want %lld)", num("SELECT SUM(LENGTH(v)) FROM e"), want);
    }
    snap_index_test();
    long_write_test();
    index_keep_test();
    long_read_test();
    multi_read_test();
    postscan_yield_test();
    rr_test();
    txread_test();
    ddl_mdl_test();
    default_session_iso_test();
    composite_row_lock_test();
    lane_test();
    db_shutdown();
    if (system("rm -rf sv_sess_crash")) {}
    if (g_fail) { printf("session tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d session checks passed\n", g_tests, g_tests);
    return 0;
}
