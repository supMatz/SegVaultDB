// Test SQL end-to-end: ogni caso confronta il risultato esatto.
//   atteso "a|b;c|d"   righe (celle separate da |, righe da ;), NULL scritto NULL
//   atteso "ERR:testo" lo statement deve fallire con un messaggio che contiene testo
//   atteso "OK:n"      statement senza risultato, n righe modificate
//   atteso "#n"        solo il numero di righe
#include "src/bridge/db_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>
#include "src/query/regex.h"
#define SV_HARNESS_TMP_ONLY
#include "harness.h"

static int tests = 0, failed = 0;
static double now_ms_sql(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }
#define CHECK_SQL(cond, ...) do { tests++; if (!(cond)) { failed++; printf("FAIL %d: ", tests); printf(__VA_ARGS__); printf("\n"); } } while (0)

size_t executor_index_bytes(void);   // src/query/executor.c
void executor_set_tree_sort_block(size_t bytes);   // src/query/memindex.c

static void render(const QueryResult* r, char* out, size_t n) {
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; i < r->num_rows; i++) {
        for (int c = 0; c < r->num_cols; c++) {
            const Cell* cell = &r->rows[i].cells[c];
            len += (size_t)snprintf(out + len, n - len, "%s%s", c ? "|" : (i ? ";" : ""), cell->is_null ? "NULL" : cell->value);
            if (len >= n) return;
        }
    }
}

// P3.9: una regex profonda su uno stack piccolo (1 MB: il thread principale di Windows, un'applicazione che usa la
// libreria): l'errore "troppo costosa" invece di uno stack traboccato. Con i gruppi di cattura (come RewriteRule)
// '(a|b)*c' su 3 000 caratteri esauriva 1 MB prima del vecchio limite di 4 000 livelli
static int g_rx1m = -1;
static void* rx_small_stack(void* a) {
    (void)a;
    static char s[3001];
    memset(s, 'a', 3000);
    char err[200];
    SvRegex* re = sv_regex_compile("(a|b)*c", false, err, sizeof(err));
    size_t caps[4][2];
    bool m = re && sv_regex_search_caps(re, s, 0, caps, 4);
    g_rx1m = !re ? 2 : m ? 3 : sv_regex_take_limit() ? 1 : 0;
    sv_regex_free(re);
    return NULL;
}

static void t(const char* sql, const char* expect) {
    tests++;
    QueryResult* r = db_execute(sql);
    char got[8192];
    if (!r) snprintf(got, sizeof(got), "ERR:(null result)");
    else if (!r->success) snprintf(got, sizeof(got), "ERR:%s", r->error);
    else if (r->num_cols == 0) snprintf(got, sizeof(got), "OK:%lld", r->rows_affected);
    else if (expect[0] == '#') snprintf(got, sizeof(got), "#%d", r->num_rows);
    else render(r, got, sizeof(got));
    bool ok;
    if (!strncmp(expect, "ERR:", 4)) ok = !strncmp(got, "ERR:", 4) && strstr(got + 4, expect + 4);
    else ok = strcmp(got, expect) == 0;
    if (!ok) {
        failed++;
        printf("FAIL %d: %s\n   expected: %s\n   got:      %s\n", tests, sql, expect, got);
    }
    db_result_free(r);
}

// nomi e tipi delle colonne del risultato
static void cols(const char* sql, const char* expect_names, const char* expect_types) {
    tests++;
    QueryResult* r = db_execute(sql);
    char names[1024] = "", types[1024] = "";
    for (int c = 0; r && r->success && c < r->num_cols; c++) {
        snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s", c ? "|" : "", r->col_names[c]);
        snprintf(types + strlen(types), sizeof(types) - strlen(types), "%s%s", c ? "|" : "",
                 r->col_types && r->col_types[c] ? r->col_types[c] : "?");
    }
    if (!r || !r->success || strcmp(names, expect_names) || strcmp(types, expect_types)) {
        failed++;
        printf("FAIL %d: %s\n   expected: %s / %s\n   got:      %s / %s %s\n", tests, sql, expect_names, expect_types,
               names, types, r && !r->success ? r->error : "");
    }
    db_result_free(r);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// arresto anomalo: un processo figlio inserisce righe e termina senza chiudere il database;
// poi il log viene troncato a metà dell'ultima voce (crash durante la scrittura).
// Alla riapertura ci devono essere tutte le righe complete e nessun dato spazzatura.
static void crash_recovery_test(void) {
    const char* dir = "sv_crash_test";
    if (system("rm -rf sv_crash_test && mkdir -p sv_crash_test") != 0) return;
    pid_t pid = fork();                              // (il chiamante ha già chiuso il motore)
    if (pid == 0) {
        if (!db_init(dir)) _exit(2);
        const char* q[] = { "CREATE DATABASE c", "USE c", "CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(20))" };
        for (int i = 0; i < 3; i++) db_result_free(db_execute(q[i]));
        char sql[100];
        for (int i = 1; i <= 50; i++) {
            snprintf(sql, sizeof(sql), "INSERT INTO t VALUES (%d, 'row %d')", i, i);
            db_result_free(db_execute(sql));
            if (i == 20) db_result_free(db_execute("UPDATE t SET v = 'changed' WHERE id <= 5"));   // righe spostate
        }
        _exit(0);                                   // niente db_shutdown: pagine non scritte, log aperto
    }
    int st = 0;
    waitpid(pid, &st, 0);
    tests++;
    // tronca l'ultima voce del log a metà
    FILE* f = fopen("sv_crash_test/segvault.wal", "rb+");
    long size = 0;
    if (f) { fseek(f, 0, SEEK_END); size = ftell(f); fclose(f); }
    if (size > 10 && truncate("sv_crash_test/segvault.wal", size - 10) != 0) size = 0;
    if (!size) { failed++; printf("FAIL: crash test setup (no log)\n"); return; }

    if (!db_init(dir)) { failed++; printf("FAIL: reopen after crash\n"); return; }
    t("USE c", "OK:0");
    t("SELECT COUNT(*), MIN(id), MAX(id) FROM t", "49|1|49");   // l'ultima riga era nella voce troncata
    t("SELECT v FROM t WHERE id = 49", "row 49");
    t("SELECT COUNT(*) FROM t WHERE v = 'changed'", "5");                // le UPDATE rifatte dal log
    t("INSERT INTO t VALUES (50, 'again')", "OK:1");
    db_shutdown();
    if (system("rm -rf sv_crash_test") != 0) { /* nulla */ }
}

// ora locale -> secondi Unix (gli eventi si scrivono nell'ora locale, come NOW())
static long long lt(int y, int mo, int d, int h, int mi, int s) {
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s; tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

static void runs(long long now, int expect) {
    tests++;
    int got = db_events_run(now);
    if (got != expect) { failed++; printf("FAIL %d: db_events_run(%lld) ran %d events, expected %d\n", tests, now, got, expect); }
}

// P4.1: CREATE / ALTER / DROP EVENT e il pianificatore (con un'ora finta: il thread vero resta fermo)
static void events_test(void) {
    t("SET GLOBAL event_scheduler = OFF", "OK:0");
    t("SELECT @@event_scheduler, @@global.event_scheduler", "OFF|OFF");
    t("SET GLOBAL event_scheduler = maybe", "ERR:must be ON or OFF");
    t("CREATE DATABASE evdb", "OK:0");
    t("USE evdb", "OK:0");
    t("CREATE TABLE evlog (id INT AUTO_INCREMENT PRIMARY KEY, what VARCHAR(20))", "OK:0");
    t("CREATE EVENT tick ON SCHEDULE EVERY 1 HOUR STARTS '2030-01-01 00:00:00' DO INSERT INTO evlog (what) VALUES ('tick')", "OK:0");
    t("CREATE EVENT tick ON SCHEDULE EVERY 1 HOUR DO SELECT 1", "ERR:already exists");
    t("CREATE EVENT IF NOT EXISTS tick ON SCHEDULE EVERY 1 HOUR DO SELECT 1", "OK:0");
    t("CREATE EVENT once ON SCHEDULE AT '2030-01-01 00:30:00' DO INSERT INTO evlog (what) VALUES ('once')", "OK:0");
    t("CREATE EVENT gone ON SCHEDULE AT '2001-01-01 00:00:00' DO SELECT 1", "OK:0");           // passato: tolto subito
    t("CREATE EVENT kept ON SCHEDULE AT '2001-01-01 00:00:00' ON COMPLETION PRESERVE DO SELECT 1", "OK:0");
    t("CREATE EVENT bad ON SCHEDULE EVERY 0 MINUTE DO SELECT 1", "ERR:not positive");
    t("CREATE EVENT bad ON SCHEDULE EVERY 1 FORTNIGHT DO SELECT 1", "ERR:interval unit");
    t("CREATE EVENT bad ON SCHEDULE EVERY 1 DAY STARTS '2030-02-01' ENDS '2030-01-01' DO SELECT 1", "ERR:before STARTS");
    t("CREATE EVENT bad DO SELECT 1", "ERR:ON SCHEDULE");
    t("CREATE EVENT multi ON SCHEDULE AT '2030-03-01 00:00:00' DO BEGIN INSERT INTO evlog (what) VALUES ('m1'); "
      "INSERT INTO evlog (what) VALUES ('m2'); END", "OK:0");
    t("CREATE DEFINER = `root`@`localhost` EVENT broken ON SCHEDULE AT '2030-03-01 00:00:00' DO INSERT INTO nowhere VALUES (1)", "OK:0");
    t("SELECT EVENT_NAME, EVENT_TYPE, EXECUTE_AT, INTERVAL_VALUE, INTERVAL_FIELD, STARTS, ENDS, STATUS, ON_COMPLETION "
      "FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'evdb' ORDER BY 1",
      "broken|ONE TIME|2030-03-01 00:00:00|NULL|NULL|NULL|NULL|ENABLED|NOT PRESERVE;"
      "kept|ONE TIME|2001-01-01 00:00:00|NULL|NULL|NULL|NULL|DISABLED|PRESERVE;"
      "multi|ONE TIME|2030-03-01 00:00:00|NULL|NULL|NULL|NULL|ENABLED|NOT PRESERVE;"
      "once|ONE TIME|2030-01-01 00:30:00|NULL|NULL|NULL|NULL|ENABLED|NOT PRESERVE;"
      "tick|RECURRING|NULL|1|HOUR|2030-01-01 00:00:00|NULL|ENABLED|NOT PRESERVE");
    t("SHOW EVENTS LIKE 't%'", "evdb|tick|root@localhost|SYSTEM|RECURRING|NULL|1|HOUR|2030-01-01 00:00:00|NULL|ENABLED|1|"
      "utf8mb4|utf8mb4_general_ci|utf8mb4_general_ci");
    t("SHOW EVENTS FROM evdb WHERE `Name` = 'once'", "#1");
    t("SHOW CREATE EVENT tick", "tick||SYSTEM|CREATE DEFINER=`root`@`localhost` EVENT `tick` ON SCHEDULE EVERY 1 HOUR "
      "STARTS '2030-01-01 00:00:00' ON COMPLETION NOT PRESERVE ENABLE DO INSERT INTO evlog(what) VALUES ('tick')|"
      "utf8mb4|utf8mb4_general_ci|utf8mb4_general_ci");
    t("SHOW CREATE EVENT evdb.multi", "#1");

    // esecuzioni: alla partenza, poi ogni ora; quelle perse non si recuperano (come MySQL)
    runs(lt(2029, 12, 31, 23, 59, 59), 0);
    runs(lt(2030, 1, 1, 0, 0, 0), 1);
    runs(lt(2030, 1, 1, 0, 0, 1), 0);
    runs(lt(2030, 1, 1, 0, 30, 0), 1);                                  // once, poi tolto (NOT PRESERVE)
    t("SELECT COUNT(*) FROM information_schema.EVENTS WHERE EVENT_NAME = 'once'", "0");
    runs(lt(2030, 1, 1, 1, 0, 2), 1);
    runs(lt(2030, 1, 1, 5, 10, 0), 1);
    runs(lt(2030, 1, 1, 5, 59, 59), 0);
    t("SELECT what, COUNT(*) FROM evlog GROUP BY what ORDER BY what", "once|1;tick|3");
    t("SELECT LAST_EXECUTED IS NOT NULL FROM information_schema.EVENTS WHERE EVENT_NAME = 'tick'", "1");
    t("ALTER EVENT tick DISABLE", "OK:0");
    runs(lt(2030, 1, 1, 7, 0, 0), 0);
    t("ALTER EVENT tick RENAME TO tock ENABLE COMMENT 'it''s me'", "OK:0");
    t("ALTER EVENT tick ENABLE", "ERR:Unknown event");
    t("SELECT EVENT_NAME, STATUS, EVENT_COMMENT FROM information_schema.EVENTS WHERE EVENT_NAME LIKE 't%'", "tock|ENABLED|it's me");
    runs(lt(2030, 1, 1, 8, 0, 0), 1);
    t("ALTER EVENT tock DO INSERT INTO evlog (what) VALUES ('tock')", "OK:0");
    runs(lt(2030, 1, 1, 9, 0, 0), 1);
    t("SELECT what FROM evlog ORDER BY id DESC LIMIT 2", "tock;tick");
    t("DROP EVENT tock", "OK:0");
    t("DROP EVENT tock", "ERR:Unknown event");
    t("DROP EVENT IF EXISTS tock", "OK:0");

    // BEGIN ... END e un corpo che fallisce (l'errore va sul log; l'evento AT è comunque finito)
    runs(lt(2030, 3, 1, 0, 0, 0), 1);
    t("SELECT what FROM evlog WHERE what LIKE 'm%' ORDER BY id", "m1;m2");
    t("SELECT EVENT_NAME FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'evdb' ORDER BY 1", "kept");

    // ENDS con ON COMPLETION PRESERVE: dopo l'ultima esecuzione resta, disattivato
    t("CREATE EVENT shortlived ON SCHEDULE EVERY 1 MINUTE STARTS '2030-04-01 00:00:00' ENDS '2030-04-01 00:01:00' "
      "ON COMPLETION PRESERVE DO INSERT INTO evlog (what) VALUES ('short')", "OK:0");
    runs(lt(2030, 4, 1, 0, 0, 0), 1);
    runs(lt(2030, 4, 1, 0, 1, 0), 1);
    t("SELECT STATUS FROM information_schema.EVENTS WHERE EVENT_NAME = 'shortlived'", "DISABLED");
    runs(lt(2030, 4, 1, 0, 2, 0), 0);
    // mesi: dal 31 gennaio il mese dopo è l'ultimo giorno di febbraio, poi di nuovo il 31
    t("CREATE EVENT monthly ON SCHEDULE EVERY 1 MONTH STARTS '2031-01-31 10:00:00' DO INSERT INTO evlog (what) VALUES ('month')", "OK:0");
    runs(lt(2031, 1, 31, 10, 0, 0), 1);
    runs(lt(2031, 2, 27, 10, 0, 0), 0);
    runs(lt(2031, 2, 28, 10, 0, 0), 1);
    runs(lt(2031, 3, 30, 10, 0, 0), 0);
    runs(lt(2031, 3, 31, 10, 0, 0), 1);
    t("CREATE EVENT mixed ON SCHEDULE EVERY '1:30' HOUR_MINUTE STARTS '2032-01-01 00:00:00' DO SELECT 1", "OK:0");
    runs(lt(2032, 1, 1, 0, 0, 0), 2);                                   // (anche monthly: una volta, non le 9 perse)
    runs(lt(2032, 1, 1, 1, 29, 59), 0);
    runs(lt(2032, 1, 1, 1, 30, 0), 1);
    t("SHOW CREATE EVENT mixed", "mixed||SYSTEM|CREATE DEFINER=`root`@`localhost` EVENT `mixed` ON SCHEDULE EVERY '1:30' HOUR_MINUTE "
      "STARTS '2032-01-01 00:00:00' ON COMPLETION NOT PRESERVE ENABLE DO SELECT 1|utf8mb4|utf8mb4_general_ci|utf8mb4_general_ci");

    // gli eventi sopravvivono al riavvio (catalogo e log)
    db_shutdown();
    if (!db_init("sv_sql_test")) { printf("FAIL: reopen (events)\n"); failed++; return; }
    t("SET GLOBAL event_scheduler = OFF", "OK:0");
    t("USE evdb", "OK:0");
    t("SELECT EVENT_NAME, STATUS, INTERVAL_VALUE, INTERVAL_FIELD FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'evdb' ORDER BY 1",
      "kept|DISABLED|NULL|NULL;mixed|ENABLED|1:30|HOUR_MINUTE;monthly|ENABLED|1|MONTH;shortlived|DISABLED|1|MINUTE");
    // nomi qualificati: il database dell'evento è quello del nome, non quello delle tabelle del corpo
    t("DROP EVENT mixed", "OK:0");
    t("DROP EVENT monthly", "OK:0");
    t("CREATE DATABASE evother", "OK:0");
    t("CREATE TABLE evother.t (x INT)", "OK:0");
    t("CREATE EVENT evq ON SCHEDULE EVERY 1 HOUR STARTS '2040-01-01 00:00:00' DO INSERT INTO evlog (what) VALUES ('q')", "OK:0");
    t("CREATE EVENT evq2 ON SCHEDULE EVERY 1 HOUR STARTS '2040-01-01 00:00:00' DO INSERT INTO evother.t VALUES (1)", "OK:0");
    // (lo stesso per procedure e trigger: prima CREATE PROCEDURE p() ... evother.t creava p in evother)
    t("CREATE PROCEDURE evp() SELECT COUNT(*) FROM evother.t", "OK:0");
    t("CREATE TRIGGER evtr AFTER INSERT ON evlog FOR EACH ROW SET @evtr = (SELECT COUNT(*) FROM evother.t)", "OK:0");
    t("SELECT ROUTINE_SCHEMA FROM information_schema.ROUTINES WHERE ROUTINE_NAME = 'evp'", "evdb");
    t("SELECT TRIGGER_SCHEMA FROM information_schema.TRIGGERS WHERE TRIGGER_NAME = 'evtr'", "evdb");
    t("CALL evp()", "0");
    t("DROP PROCEDURE evp", "OK:0");
    t("DROP TRIGGER evtr", "OK:0");
    t("CREATE EVENT evother.evr ON SCHEDULE EVERY 1 HOUR STARTS '2040-01-01 00:00:00' DO INSERT INTO t VALUES (2)", "OK:0");
    t("SELECT DATABASE()", "evdb");
    t("SELECT EVENT_SCHEMA, EVENT_NAME FROM information_schema.EVENTS WHERE EVENT_NAME LIKE 'ev%' ORDER BY 2", "evdb|evq;evdb|evq2;evother|evr");
    t("ALTER EVENT evother.evr RENAME TO evdb.evr", "ERR:another database");
    t("ALTER EVENT evother.evr COMMENT 'altro'", "OK:0");
    t("SHOW CREATE EVENT evother.evr", "#1");
    runs(lt(2040, 1, 1, 0, 0, 0), 3);
    t("SELECT x FROM evother.t ORDER BY x", "1;2");           // evq2 (in evdb) scrive in evother.t
    t("SELECT COUNT(*) FROM evlog WHERE what = 'q'", "1");
    t("DROP EVENT evq2", "OK:0");
    // INSERT / UPDATE / DELETE su altro.t dentro procedure e trigger: l'istruzione gira in quel database
    t("CREATE PROCEDURE evp2() BEGIN INSERT INTO evother.t VALUES (10); UPDATE evother.t SET x = x * 10 WHERE x = 10; "
      "DELETE FROM evother.t WHERE x = 1; END", "OK:0");
    t("CALL evp2()", "OK:3");                                 // (righe di tutte e tre le istruzioni)
    t("SELECT x FROM evother.t ORDER BY x", "2;100");
    t("CREATE TRIGGER evtr2 AFTER INSERT ON evlog FOR EACH ROW INSERT INTO evother.t VALUES (NEW.id + 1000)", "OK:0");
    t("INSERT INTO evlog (id, what) VALUES (500, 'trg')", "OK:1");
    t("SELECT x FROM evother.t ORDER BY x", "2;100;1500");
    t("CREATE PROCEDURE evp3() INSERT INTO evlog (what) SELECT CONCAT('n', x) FROM evother.t WHERE x = 2", "OK:0");
    t("CALL evp3()", "OK:1");                                 // (destinazione qui, sorgente qualificata: nessun cambio)
    t("SELECT COUNT(*) FROM evlog WHERE what = 'n2'", "1");
    t("CREATE PROCEDURE evp4() INSERT INTO evother.t SELECT id FROM evlog", "OK:0");
    t("CALL evp4()", "ERR:different databases");             // (come fuori da una routine)
    t("CREATE PROCEDURE evp5() INSERT INTO nowhere.t VALUES (1)", "OK:0");
    t("CALL evp5()", "ERR:Unknown database 'nowhere'");
    t("SELECT DATABASE()", "evdb");
    t("DROP TRIGGER evtr2", "OK:0");
    t("DROP PROCEDURE evp2", "OK:0"); t("DROP PROCEDURE evp3", "OK:0"); t("DROP PROCEDURE evp4", "OK:0"); t("DROP PROCEDURE evp5", "OK:0");
    t("DROP EVENT evother.evr", "OK:0");
    t("DROP EVENT evq", "OK:0");
    t("DROP DATABASE evother", "OK:0");
    t("SELECT DATABASE()", "evdb");

    // il thread vero, con l'orologio vero: EVERY 1 SECOND scrive almeno due volte in 3 secondi
    t("SET GLOBAL event_scheduler = ON", "OK:0");
    t("CREATE TABLE beat (id INT AUTO_INCREMENT PRIMARY KEY, at DATETIME)", "OK:0");
    t("CREATE EVENT heart ON SCHEDULE EVERY 1 SECOND DO INSERT INTO beat (at) VALUES (NOW())", "OK:0");
    int beats = 0;
    for (int i = 0; i < 40 && beats < 2; i++) {
        usleep(100000);
        QueryResult* r = db_execute("SELECT COUNT(*) FROM beat");
        if (r && r->success && r->num_rows == 1) beats = atoi(r->rows[0].cells[0].value);
        db_result_free(r);
    }
    tests++;
    if (beats < 2) { failed++; printf("FAIL %d: the event scheduler thread ran heart %d times in 4 s\n", tests, beats); }
    // la sessione predefinita (la GUI) non vede mai lo stato della sessione del pianificatore: prima, fra un'istruzione
    // e l'altra dell'evento, una query della GUI girava senza database corrente ("No database selected")
    {
        for (int i = 0; i < 30; i++) {                     // tante passate al secondo: tante finestre fra le istruzioni
            char q[160];
            snprintf(q, sizeof(q), "CREATE EVENT pulse%d ON SCHEDULE EVERY 1 SECOND DO INSERT INTO beat (at) VALUES (NOW())", i);
            QueryResult* r = db_execute(q);
            db_result_free(r);
        }
        int wrong = 0, total = 0;
        char seen[128] = "";
        double t_end = now_ms() + 2500;
        while (now_ms() < t_end) {
            QueryResult* r = db_execute("SELECT DATABASE()");
            total++;
            if (!r || !r->success || r->num_rows != 1 || r->rows[0].cells[0].is_null || strcmp(r->rows[0].cells[0].value, "evdb")) {
                if (!wrong) snprintf(seen, sizeof(seen), "%.100s", r && !r->success ? r->error : r && r->num_rows && !r->rows[0].cells[0].is_null ? r->rows[0].cells[0].value : "NULL");
                wrong++;
            }
            db_result_free(r);
        }
        tests++;
        if (wrong) { failed++; printf("FAIL %d: %d of %d queries of the default session saw the scheduler's session (%s)\n", tests, wrong, total, seen); }
    }
    t("SET GLOBAL event_scheduler = OFF", "OK:0");
    t("DROP DATABASE evdb", "OK:0");
    t("SET GLOBAL event_scheduler = ON", "OK:0");
}

// testo lungo: n caratteri 'a'..'z' ripetuti, poi il suffisso (stringhe che differiscono solo alla fine)
static char* longtext(int n, const char* suffix) {
    size_t sl = strlen(suffix);
    char* b = malloc((size_t)n + sl + 1);
    for (int i = 0; i < n; i++) b[i] = (char)('a' + i % 26);
    memcpy(b + n, suffix, sl + 1);
    return b;
}

// SQL con %s sostituiti dai testi lunghi
static void tl(const char* fmt, const char* a, const char* b, const char* expect) {
    size_t n = strlen(fmt) + (a ? strlen(a) : 0) + (b ? strlen(b) : 0) + 1;
    char* q = malloc(n);
    snprintf(q, n, fmt, a ? a : "", b ? b : "");
    t(q, expect);
    free(q);
}

// origine delle colonne: "tabella.colonna" o "-" per le calcolate; "" se il risultato non è modificabile
static void origin(const char* sql, const char* expect) {
    tests++;
    QueryResult* r = db_execute(sql);
    char got[512] = "";
    if (!r || !r->success) snprintf(got, sizeof(got), "ERR:%.400s", r ? r->error : "null");
    else if (r->col_tables)
        for (int c = 0; c < r->num_cols; c++)
            snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%s%s%s", c ? "|" : "",
                     r->col_tables[c] ? r->col_tables[c] : "-", r->col_tables[c] ? "." : "", r->col_columns[c] ? r->col_columns[c] : "");
    if (strcmp(got, expect)) { failed++; printf("FAIL %d: %s\n   expected: %s\n   got:      %s\n", tests, sql, expect, got); }
    db_result_free(r);
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    if (system("rm -rf sv_sql_test && mkdir -p sv_sql_test") != 0) return 1;
    if (!db_init("sv_sql_test")) { printf("FAIL: db_init\n"); return 1; }

    t("CREATE DATABASE shop", "OK:0");
    t("USE shop", "OK:0");

    // ── espressioni ──
    t("CREATE TABLE n (id INT PRIMARY KEY, a INT, b INT, f FLOAT, s VARCHAR(20))", "OK:0");
    t("INSERT INTO n VALUES (1, 7, 2, 1.5, 'Hello'), (2, -3, 0, NULL, NULL), (3, NULL, 4, 2.25, 'abc')", "OK:3");
    t("SELECT a + b * 2, (a + b) * 2, a - -b, -a FROM n WHERE id = 1", "11|18|9|-7");
    t("SELECT a / b, a / 0, 7 / 2 FROM n WHERE id = 1", "3.5000|NULL|3.5000");   // intero / intero: DECIMAL scala 4, come MySQL
    t("SELECT a + NULL, NULL = NULL, a IS NULL FROM n WHERE id = 3", "NULL|NULL|1");
    t("SELECT 9223372036854775807 + 1 FROM n WHERE id = 1", "ERR:out of range");
    t("SELECT f * 2 FROM n ORDER BY id", "3;NULL;4.5");
    t("SELECT id FROM n WHERE a * 2 > b + 5", "1");
    t("SELECT id FROM n WHERE NOT (a = 7)", "2");                       // NULL non diventa vero
    t("SELECT id FROM n WHERE NOT (a = 7) OR a IS NULL", "2;3");
    t("SELECT id FROM n WHERE a > 0 OR b > 3", "1;3");                 // NULL OR vero = vero
    t("SELECT id FROM n WHERE a > 0 AND b > 3", "");                   // NULL AND vero = NULL
    t("SELECT id FROM n WHERE a IN (7, NULL)", "1");
    t("SELECT id FROM n WHERE a NOT IN (7, NULL)", "");                // NOT IN con NULL: mai vero
    t("SELECT id FROM n WHERE b BETWEEN a AND a + 10", "2");
    t("SELECT id FROM n WHERE s LIKE 'h%' AND s NOT LIKE '%x%'", "1");
    t("SELECT id FROM n WHERE s LIKE NULL", "");
    // date-time con i decimali dei secondi (come datetime(3) di MySQL)
    t("CREATE TABLE dtf (id INT PRIMARY KEY, d DATETIME)", "OK:0");
    t("INSERT INTO dtf VALUES (1, '2024-03-01 09:00:00.123'), (2, '2024-03-01 09:00:00')", "OK:2");
    t("INSERT INTO dtf VALUES (3, '2024-03-01 09:00:00.1234567')", "ERR:date-time");
    t("INSERT INTO dtf VALUES (3, '2024-03-01 09:00:00.')", "ERR:date-time");
    t("SELECT id FROM dtf ORDER BY d", "2;1");
    // MO1: controllo senza sscanf, gli stessi bordi (ore, giorni del mese, cifre al posto giusto)
    t("INSERT INTO dtf VALUES (4, '2024-02-29 23:59:59')", "OK:1");
    t("INSERT INTO dtf VALUES (5, '2023-02-29 10:00:00')", "ERR:");
    t("INSERT INTO dtf VALUES (5, '2024-03-01 24:00:00')", "ERR:date-time");
    t("INSERT INTO dtf VALUES (5, '2024-03-01 09:60:00')", "ERR:date-time");
    t("INSERT INTO dtf VALUES (5, '2024-3-01 09:00:00')", "ERR:");
    t("INSERT INTO dtf VALUES (5, '2024-03-01 9:00:00')", "OK:1");       // ora di una cifra: la via lenta, come MySQL
    t("INSERT INTO dtf VALUES (6, '2024-03-01')", "OK:1");               // la sola data resta valida
    t("CREATE TABLE dcm (id INT PRIMARY KEY, v DECIMAL(5,2))", "OK:0");
    t("INSERT INTO dcm VALUES (1, 999.99), (2, -999.99), (3, 999.994)", "OK:3");
    t("INSERT INTO dcm VALUES (4, 999.995)", "ERR:");
    t("DROP TABLE dcm", "OK:0");
    t("DROP TABLE dtf", "OK:0");
    // indici: UNIQUE (= vincolo) e su più colonne (accelera con la prima), sintassi di MySQL
    t("CREATE TABLE ux (id INT PRIMARY KEY, a INT, b VARCHAR(10))", "OK:0");
    t("INSERT INTO ux VALUES (1, 1, 'x'), (2, 1, 'y')", "OK:2");
    t("CREATE UNIQUE INDEX uq_ab ON ux (a, b)", "OK:0");
    t("INSERT INTO ux VALUES (3, 1, 'x')", "ERR:Duplicate");
    t("INSERT INTO ux VALUES (3, 1, 'z')", "OK:1");
    t("CREATE UNIQUE INDEX uq_a ON ux (a)", "ERR:duplicate values");
    t("CREATE INDEX ix_ab ON ux (a DESC, b(5)) USING BTREE", "OK:0");
    t("SELECT id FROM ux WHERE a = 1 AND b = 'z'", "3");
    t("DROP INDEX uq_ab ON ux", "OK:0");
    t("INSERT INTO ux VALUES (4, 1, 'x')", "OK:1");
    t("DROP INDEX ix_ab ON ux", "OK:0");
    t("DROP INDEX nope ON ux", "ERR:Index not found");
    t("DROP TABLE ux", "OK:0");
    // LIKE ... ESCAPE: il carattere dopo l'escape vale per sé
    t("CREATE TABLE lk (id INT PRIMARY KEY, s VARCHAR(30))", "OK:0");
    t("INSERT INTO lk VALUES (1, '100%'), (2, '100 euro'), (3, 'a_b'), (4, 'axb'), (5, 'c!d')", "OK:5");
    t("SELECT id FROM lk WHERE s LIKE '100!%' ESCAPE '!'", "1");
    t("SELECT id FROM lk WHERE s LIKE '%!%%' ESCAPE '!' ORDER BY id", "1");
    t("SELECT id FROM lk WHERE s LIKE 'a\\_b' ESCAPE '\\\\'", "3");      // in SQL il backslash si scrive '\\'
    t("SELECT id FROM lk WHERE s LIKE 'a#_b' ESCAPE '#'", "3");
    t("SELECT id FROM lk WHERE s LIKE 'a_b' ORDER BY id", "3;4");
    t("SELECT id FROM lk WHERE s LIKE 'c!!d' ESCAPE '!'", "5");
    t("SELECT id FROM lk WHERE s NOT LIKE '%!%%' ESCAPE '!' ORDER BY id", "2;3;4;5");
    t("SELECT id FROM lk WHERE s LIKE 'A!_B' ESCAPE '!'", "3");
    t("SELECT id FROM lk WHERE s LIKE '1%' ESCAPE 'ab'", "ERR:single character");
    t("SELECT '50%' LIKE '50!%' ESCAPE '!', '50x' LIKE '50!%' ESCAPE '!' FROM lk WHERE id = 1", "1|0");
    // letterali di bit di MySQL (MariaDB: BIT(4) DEFAULT b'101' in SHOW CREATE TABLE)
    t("SELECT b'0101', B'11', 0b101, b'' + 0 FROM lk WHERE id = 1", "5|3|5|0");
    t("CREATE TABLE bl (id INT, f BIT(4) DEFAULT b'101')", "OK:0");
    t("INSERT INTO bl (id) VALUES (1)", "OK:1");
    t("SELECT f + 0 FROM bl", "5");
    t("CREATE VIEW lkv AS SELECT id FROM lk WHERE s LIKE '%!_%' ESCAPE '!'", "OK:0");
    t("SELECT * FROM lkv", "3");
    t("DROP VIEW lkv", "OK:0");
    t("DROP TABLE lk", "OK:0");
    // JSON (come MySQL): funzioni e operatori -> / ->>
    t("CREATE TABLE js (id INT PRIMARY KEY, doc TEXT)", "OK:0");
    t("INSERT INTO js VALUES (1, '{\"nome\": \"Ada\", \"età\": 36, \"tag\": [\"a\", \"b\", {\"x\": 1.5}], \"ok\": true, \"n\": null}'), (2, '[1, 2, 3]'), (3, 'non json')", "OK:3");
    t("SELECT JSON_VALID(doc) FROM js ORDER BY id", "1;1;0");
    t("SELECT JSON_EXTRACT(doc, '$.nome') FROM js WHERE id = 1", "\"Ada\"");
    t("SELECT JSON_UNQUOTE(JSON_EXTRACT(doc, '$.nome')) FROM js WHERE id = 1", "Ada");
    t("SELECT doc->'$.nome', doc->>'$.nome', doc->>'$.\"età\"' FROM js WHERE id = 1", "\"Ada\"|Ada|36");
    t("SELECT doc->'$.tag[2].x', doc->>'$.tag[1]', doc->'$.manca' FROM js WHERE id = 1", "1.5|b|NULL");
    t("SELECT JSON_TYPE(doc), JSON_LENGTH(doc), JSON_LENGTH(doc, '$.tag') FROM js WHERE id = 1", "OBJECT|5|3");
    t("SELECT JSON_TYPE(doc->'$.ok'), JSON_TYPE(doc->'$.n'), JSON_TYPE(doc->'$.tag[2].x') FROM js WHERE id = 1", "BOOLEAN|NULL|DOUBLE");
    t("SELECT doc->'$[1]', JSON_LENGTH(doc), JSON_TYPE(doc->'$[0]') FROM js WHERE id = 2", "2|3|INTEGER");
    t("SELECT id FROM js WHERE doc->>'$.nome' = 'Ada'", "1");
    t("SELECT id FROM js WHERE JSON_VALID(doc) AND doc->'$[0]' = 1", "2");
    t("SELECT doc- >'$.nome' FROM js WHERE id = 1", "ERR:Expected a value or a column");   // - > staccati non sono ->
    t("SELECT JSON_TYPE(doc) FROM js WHERE id = 3", "ERR:Invalid JSON");
    t("SELECT JSON_OBJECT('a', 1, 'b', 'x\"y', 'c', NULL, 'd', JSON_ARRAY(1, 'z')) FROM js WHERE id = 1",
      "{\"a\": 1, \"b\": \"x\\\"y\", \"c\": null, \"d\": [1, \"z\"]}");
    t("SELECT JSON_ARRAY(), JSON_OBJECT() FROM js WHERE id = 1", "[]|{}");
    t("SELECT JSON_OBJECT('a') FROM js WHERE id = 1", "ERR:key, value");
    t("SELECT JSON_UNQUOTE('\"a\\\\nb\\\\u00e8\"') FROM js WHERE id = 1", "a\nb\xc3\xa8");
    t("SELECT 5 - -3, 7 -1 FROM js WHERE id = 1", "8|6");
    t("DROP TABLE js", "OK:0");
    // nomi qualificati col database: db.tabella (lo statement gira in quel database)
    t("CREATE DATABASE altro", "OK:0");
    t("CREATE TABLE altro.p (id INT PRIMARY KEY, nome VARCHAR(20))", "OK:0");
    t("CREATE TABLE altro.q (id INT PRIMARY KEY, p_id INT REFERENCES p(id))", "OK:0");
    t("INSERT INTO altro.p VALUES (1, 'uno'), (2, 'due')", "OK:2");
    t("INSERT INTO `altro`.`q` VALUES (10, 1), (11, 2)", "OK:2");
    t("SELECT altro.p.nome, x.id FROM altro.p JOIN altro.q x ON x.p_id = altro.p.id ORDER BY x.id", "uno|10;due|11");
    t("SELECT nome FROM altro.p WHERE id IN (SELECT p_id FROM altro.q WHERE id = 11)", "due");
    t("UPDATE altro.p SET nome = 'UNO' WHERE id = 1", "OK:1");
    t("DELETE FROM altro.q WHERE id = 11", "OK:1");
    t("SELECT COUNT(*) FROM altro.q", "1");
    t("SELECT nome FROM altro.p p WHERE p.id = 1", "UNO");
    t("SELECT * FROM p", "ERR:");                                       // il database corrente non cambia
    t("SELECT * FROM altro.p JOIN js ON 1 = 1", "ERR:'js' not found");          // js: database corrente (dove non c'è più)
    t("SELECT * FROM nessuno.p", "ERR:Unknown database");
    t("SELECT * FROM altro.p, shop.js", "ERR:not found");
    t("CREATE INDEX ix_nome ON altro.p (nome)", "OK:0");
    t("DROP INDEX ix_nome ON altro.p", "OK:0");
    t("ALTER TABLE altro.p ADD COLUMN eta INT", "OK:0");
    t("CREATE VIEW altro.vp AS SELECT id, nome FROM altro.p", "OK:0");          // anche le viste col database
    t("SELECT nome FROM altro.vp WHERE id = 1", "UNO");
    t("SELECT * FROM vp", "ERR:");
    t("DROP VIEW altro.vp", "OK:0");
    t("CREATE TABLE altro.`str``ano` (a INT)", "ERR:cannot be empty or contain a backtick");   // `` vale un backtick, vietato nei nomi
    t("SELECT `x``y` FROM altro.p", "ERR:Unknown column 'x`y'");
    t("SELECT `x```", "ERR:");
    t("CREATE VIEW altro.va AS SELECT nome AS `n``m` FROM altro.p", "OK:0");    // alias ricostruito col backtick raddoppiato
    t("SELECT * FROM altro.va WHERE `n``m` = 'UNO'", "UNO");
    t("DROP VIEW altro.va", "OK:0");
    t("DROP TABLE altro.q", "OK:0");
    t("DROP TABLE altro.p", "OK:0");
    t("DROP DATABASE altro", "OK:0");
    // stored procedure: parametri IN, IF / SIGNAL, risultato dell'ultima SELECT, atomiche
    t("CREATE TABLE conto (id INT PRIMARY KEY, saldo INT CHECK (saldo >= 0))", "OK:0");
    t("INSERT INTO conto VALUES (1, 100), (2, 50)", "OK:2");
    t("CREATE PROCEDURE bonifico(IN da INT, a INT, importo INT)\n"
      "BEGIN\n"
      "  IF importo <= 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'importo non valido'; END IF;\n"
      "  UPDATE conto SET saldo = saldo - importo WHERE id = da;\n"
      "  UPDATE conto SET saldo = saldo + importo WHERE id = a;\n"
      "  SELECT id, saldo FROM conto ORDER BY id;\n"
      "END", "OK:0");
    t("CALL bonifico(1, 2, 30)", "1|70;2|80");
    t("CALL bonifico(1, 2, 0)", "ERR:importo non valido");
    t("CALL bonifico(1, 2, 500)", "ERR:CHECK");                            // il primo UPDATE viola il vincolo
    t("CALL bonifico(2, 1, 80)", "1|150;2|0");
    t("CALL bonifico(2, 1, 1)", "ERR:Procedure 'bonifico'");               // il secondo passo fallisce: niente cambia
    t("SELECT saldo FROM conto ORDER BY id", "150;0");
    t("CALL bonifico(1, 2)", "ERR:expects 3 arguments");
    t("CALL nessuna()", "ERR:not found");
    t("CREATE PROCEDURE bonifico() SELECT 1", "ERR:already exists");
    t("CREATE PROCEDURE IF NOT EXISTS bonifico() SELECT 1", "OK:0");
    t("CREATE PROCEDURE nome_di(cid INT) SELECT CONCAT('conto ', id, ': ', saldo) FROM conto WHERE id = cid", "OK:0");
    t("CALL nome_di(1 + 1)", "conto 2: 0");
    t("CREATE PROCEDURE testo(s VARCHAR(20)) SELECT UPPER(s), LENGTH(s) FROM conto WHERE id = 1", "OK:0");
    t("CALL testo('l''ape')", "L'APE|5");
    t("CALL testo(NULL)", "NULL|NULL");
    t("CREATE PROCEDURE doppio(x INT) BEGIN CALL nome_di(x); INSERT INTO conto VALUES (x + 10, 5); END", "OK:0");
    t("CALL doppio(1)", "conto 1: 150");                                // la SELECT della CALL annidata
    t("SELECT COUNT(*) FROM conto", "3");
    t("CREATE PROCEDURE ricorsiva() CALL ricorsiva()", "OK:0");
    t("CALL ricorsiva()", "ERR:nested too deeply");
    t("CREATE PROCEDURE cattiva(OUT x INT) SELECT 1", "OK:0");                // parametri OUT e INOUT ammessi
    t("DROP PROCEDURE cattiva", "OK:0");
    t("CREATE PROCEDURE cattiva(x INT) BEGIN DROP TABLE conto; END", "OK:0");     // DROP solo delle tabelle TEMPORARY:
    t("CALL cattiva(1)", "ERR:Only TEMPORARY tables");                            // controllato all'esecuzione
    t("SELECT COUNT(*) FROM conto", "#1");
    t("DROP PROCEDURE cattiva", "OK:0");
    t("CREATE PROCEDURE cattiva(x INT, x INT) SELECT 1", "ERR:Duplicate parameter");
    t("DROP PROCEDURE ricorsiva", "OK:0");
    t("DROP PROCEDURE ricorsiva", "ERR:not found");
    t("DROP PROCEDURE IF EXISTS ricorsiva", "OK:0");
    t("DROP PROCEDURE doppio", "OK:0");
    t("DROP PROCEDURE testo", "OK:0");
    t("DROP PROCEDURE nome_di", "OK:0");
    t("DROP PROCEDURE bonifico", "OK:0");
    t("DROP TABLE conto", "OK:0");
    // ricerca full-text: MATCH ... AGAINST (come MySQL, anche BOOLEAN MODE)
    t("CREATE TABLE art (id INT PRIMARY KEY, titolo VARCHAR(60), testo TEXT)", "OK:0");
    t("INSERT INTO art VALUES (1, 'Basi di dati', 'Le basi di dati relazionali usano SQL. SQL è standard.'),"
      " (2, 'Reti', 'Protocolli di rete: TCP e IP.'), (3, 'Database NoSQL', 'Documenti JSON, niente SQL classico.'),"
      " (4, 'Città', 'Perché la città è bella')", "OK:4");
    t("SELECT id FROM art WHERE MATCH(titolo, testo) AGAINST('sql') ORDER BY MATCH(titolo, testo) AGAINST('sql') DESC, id", "1;3");
    t("SELECT id, ROUND(MATCH(titolo, testo) AGAINST('SQL'), 6) FROM art ORDER BY id", "1|0.181238;2|0;3|0.090619;4|0");
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST('tcp json') ORDER BY id", "2;3");
    t("SELECT id FROM art WHERE MATCH(titolo, testo) AGAINST('+sql -nosql' IN BOOLEAN MODE)", "1");
    t("SELECT id FROM art WHERE MATCH(titolo, testo) AGAINST('relaz*' IN BOOLEAN MODE)", "1");
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST('relaz*')", "");                        // senza BOOLEAN MODE niente prefissi
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST('\"di rete\"' IN BOOLEAN MODE)", "2");
    t("SELECT id FROM art WHERE MATCH(titolo, testo) AGAINST('+basi +reti' IN BOOLEAN MODE)", "");
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST('CITTÀ città' IN NATURAL LANGUAGE MODE)", "4");
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST('sql' WITH QUERY EXPANSION) ORDER BY id", "1;3");
    t("SELECT id FROM art WHERE MATCH(testo) AGAINST(NULL)", "");
    t("SELECT id FROM art WHERE MATCH(testo) 'x'", "ERR:Expected AGAINST");
    // P4.3: rilevanza come InnoDB (TF x IDF^2, IDF = log10(righe / righe con la parola); parola in tutte le righe:
    // log10(1.0001); parole vuote e sotto i 3 caratteri ignorate). Valori attesi presi da MariaDB 10.11 InnoDB
    t("CREATE TABLE ftr (id INT PRIMARY KEY, b TEXT, FULLTEXT KEY (b))", "OK:0");
    t("INSERT INTO ftr VALUES (1,'MySQL database tutorial'),(2,'database database design'),(3,'cooking recipes'),(4,'the database of recipes')", "OK:4");
    t("SELECT id FROM ftr WHERE MATCH(b) AGAINST('database recipes') ORDER BY MATCH(b) AGAINST('database recipes') DESC", "4;3;2;1");
    t("SELECT id, ROUND(MATCH(b) AGAINST('database recipes'), 6) FROM ftr ORDER BY id", "1|0.01561;2|0.031219;3|0.090619;4|0.106229");
    t("SELECT COUNT(*) FROM ftr WHERE MATCH(b) AGAINST('the of is')", "0");
    t("SELECT id, ROUND(MATCH(b) AGAINST('+database -design' IN BOOLEAN MODE), 6) FROM ftr ORDER BY id", "1|0.01561;2|0;3|0;4|0.01561");
    t("SELECT id, ROUND(MATCH(b) AGAINST('data*' IN BOOLEAN MODE), 6) FROM ftr ORDER BY id", "1|0.01561;2|0.031219;3|0;4|0.01561");
    t("SELECT id, ROUND(MATCH(b) AGAINST('\"database tutorial\"' IN BOOLEAN MODE), 6) FROM ftr ORDER BY id", "1|0.378086;2|0;3|0;4|0");
    t("CREATE TABLE allw (id INT PRIMARY KEY, b TEXT)", "OK:0");
    t("INSERT INTO allw VALUES (1,'common apple'),(2,'common pear'),(3,'common plum')", "OK:3");
    t("SELECT COUNT(*) FROM allw WHERE MATCH(b) AGAINST('common')", "3");
    t("SELECT id, ROUND(MATCH(b) AGAINST('common apple'), 6) FROM allw ORDER BY id", "1|0.227645;2|0;3|0");
    t("DROP TABLE ftr", "OK:0");
    t("DROP TABLE allw", "OK:0");
    t("DROP TABLE art", "OK:0");
    // viste: OR REPLACE, ALTER, colonne, opzioni MySQL, SHOW CREATE VIEW / FULL TABLES, DESCRIBE, controlli
    t("CREATE TABLE vt (id INT PRIMARY KEY, v INT)", "OK:0");
    t("INSERT INTO vt VALUES (1, 5), (2, 20)", "OK:2");
    t("CREATE VIEW vg AS SELECT id, v FROM vt WHERE v > 10", "OK:0");
    t("CREATE VIEW vg AS SELECT id FROM vt", "ERR:already exists");
    t("CREATE OR REPLACE VIEW vg AS SELECT id FROM vt", "OK:0");
    t("SELECT * FROM vg ORDER BY id", "1;2");
    t("ALTER VIEW vg AS SELECT v FROM vt WITH CASCADED CHECK OPTION", "OK:0");
    t("SELECT * FROM vg ORDER BY v", "5;20");
    t("ALTER VIEW nessuna AS SELECT 1", "ERR:not found");
    t("CREATE VIEW vc (a, b) AS SELECT id, v FROM vt", "OK:0");
    t("SELECT b FROM vc WHERE a = 2", "20");
    t("CREATE VIEW vbad (a) AS SELECT id, v FROM vt", "ERR:names 1 column");
    t("CREATE VIEW vself AS SELECT * FROM vself", "ERR:not found");
    t("CREATE VIEW vbad AS SELECT nessuna FROM vt", "ERR:Unknown column");
    t("CREATE VIEW vh AS SELECT * FROM vg", "OK:0");
    t("CREATE OR REPLACE VIEW vg AS SELECT * FROM vh", "ERR:not found");             // niente cicli
    t("CREATE OR REPLACE ALGORITHM=UNDEFINED DEFINER=`root`@`localhost` SQL SECURITY DEFINER VIEW vm AS select `vt`.`id` AS `id` from `vt`", "OK:0");
    t("SELECT COUNT(*) FROM vm", "2");
    t("CREATE OR REPLACE TABLE vx (id INT)", "ERR:only supported for views");
    t("CREATE VIEW vt AS SELECT 1", "ERR:already exists");
    t("SHOW CREATE VIEW vc", "vc|CREATE VIEW `vc` AS WITH vc (a, b) AS (SELECT id, v FROM vt) SELECT * FROM vc|utf8mb4|utf8mb4_general_ci");
    t("SHOW CREATE TABLE vc", "vc|CREATE VIEW `vc` AS WITH vc (a, b) AS (SELECT id, v FROM vt) SELECT * FROM vc|utf8mb4|utf8mb4_general_ci");   // (come MySQL: mysqldump)
    t("DESCRIBE vc", "a|INT|YES|;b|INT|YES|");
    t("SELECT id FROM vt WITH", "ERR:");
    t("DROP VIEW vm", "OK:0");
    t("DROP VIEW vh", "OK:0");
    t("DROP VIEW vc", "OK:0");
    t("DROP VIEW vg", "OK:0");
    t("DROP TABLE vt", "OK:0");
    // funzioni chieste dai driver MySQL
    t("SELECT DATABASE(), SCHEMA(), VERSION()", "shop|shop|8.0.35-SegVault");
    t("CREATE TABLE li (id INT PRIMARY KEY AUTO_INCREMENT, x INT)", "OK:0");
    t("INSERT INTO li (x) VALUES (1), (2)", "OK:2");
    t("SELECT LAST_INSERT_ID()", "1");                 // come MySQL: il PRIMO id generato dallo statement
    t("INSERT INTO li (x) VALUES (3)", "OK:1");
    t("SELECT LAST_INSERT_ID()", "3");
    t("SELECT 1 FROM DUAL WHERE 1 = 1", "1");
    // DATE / DATETIME confrontati con stringhe come MySQL (prima testo contro testo: niente uguaglianze, bordi sbagliati)
    t("CREATE TABLE tdt (id INT PRIMARY KEY, d DATE, t DATETIME, s VARCHAR(20), INDEX (t))", "OK:0");
    t("INSERT INTO tdt VALUES (1, '2024-01-15', '2024-01-15 10:00:00', '2024-02-01'), (2, '2024-02-01', '2024-02-01 00:00:00', 'x')", "OK:2");
    t("SELECT id FROM tdt WHERE t = '2024-02-01'", "2");
    t("SELECT id FROM tdt WHERE d = '2024-01-15 00:00:00'", "1");
    t("SELECT COUNT(*) FROM tdt WHERE t > '2024-02-01'", "0");
    t("SELECT id FROM tdt WHERE t IN ('2024-02-01') OR d = '2024-1-15' ORDER BY id", "1;2");
    t("SELECT id FROM tdt WHERE t BETWEEN '2024-01-15' AND '2024-02-01' ORDER BY id", "1;2");
    t("SELECT id FROM tdt WHERE s = '2024-02-01 00:00:00'", "");            // VARCHAR: confronto fra testi
    t("DROP TABLE tdt", "OK:0");
    // AUD-9: MODIFY con NOT NULL / DEFAULT è un passo solo: se fallisce, nemmeno il tipo cambia
    t("CREATE TABLE am9 (id INT PRIMARY KEY, a INT, ts DATETIME)", "OK:0");
    t("INSERT INTO am9 VALUES (1, 10, NULL), (2, NULL, NULL)", "OK:2");
    t("ALTER TABLE am9 MODIFY a BIGINT NOT NULL", "ERR:contains NULL");
    t("SELECT column_type, is_nullable FROM information_schema.columns WHERE table_name = 'am9' AND column_name = 'a'", "int|YES");
    t("ALTER TABLE am9 MODIFY a BIGINT DEFAULT 'abc'", "ERR:DEFAULT does not fit");
    t("ALTER TABLE am9 MODIFY ts DATETIME DEFAULT CURRENT_TIMESTAMP", "OK:0");
    t("INSERT INTO am9 (id, a) VALUES (3, 1)", "OK:1");
    t("SELECT COUNT(*) FROM am9 WHERE ts IS NOT NULL", "1");
    t("DROP TABLE am9", "OK:0");
    // AUD-7: DROP CHECK / DROP FOREIGN KEY tolgono solo un vincolo di quel tipo (prima qualunque vincolo con quel nome)
    t("CREATE TABLE dkp (id INT PRIMARY KEY)", "OK:0");
    t("CREATE TABLE dkc (id INT PRIMARY KEY, pid INT, code INT, CONSTRAINT fk1 FOREIGN KEY (pid) REFERENCES dkp(id), "
      "CONSTRAINT uq1 UNIQUE (code), CONSTRAINT ck1 CHECK (code > 0))", "OK:0");
    t("ALTER TABLE dkc DROP CHECK fk1", "ERR:is a FOREIGN KEY, not a CHECK");
    t("ALTER TABLE dkc DROP CHECK uq1", "ERR:is a UNIQUE, not a CHECK");
    t("ALTER TABLE dkc DROP FOREIGN KEY ck1", "ERR:is a CHECK, not a FOREIGN KEY");
    t("INSERT INTO dkc VALUES (1, 99, 1)", "ERR:Foreign key 'fk1' is violated");
    t("ALTER TABLE dkc DROP CHECK ck1", "OK:0");
    t("ALTER TABLE dkc DROP FOREIGN KEY fk1", "OK:0");
    t("ALTER TABLE dkc DROP CONSTRAINT uq1", "OK:0");
    t("SELECT COUNT(*) FROM information_schema.table_constraints WHERE table_name = 'dkc'", "1");
    t("DROP TABLE dkc", "OK:0");
    t("DROP TABLE dkp", "OK:0");
    // AUD-5: CREATE [UNIQUE] INDEX con più di 8 colonne (prima le colonne oltre l'ottava sparivano in silenzio)
    t("CREATE TABLE wi (c1 INT, c2 INT, c3 INT, c4 INT, c5 INT, c6 INT, c7 INT, c8 INT, c9 INT, c10 INT)", "OK:0");
    t("CREATE UNIQUE INDEX u10 ON wi (c1, c2, c3, c4, c5, c6, c7, c8, c9, c10)", "OK:0");
    t("INSERT INTO wi VALUES (1, 1, 1, 1, 1, 1, 1, 1, 1, 1), (1, 1, 1, 1, 1, 1, 1, 1, 2, 2)", "OK:2");
    t("INSERT INTO wi VALUES (1, 1, 1, 1, 1, 1, 1, 1, 2, 2)", "ERR:Duplicate entry");
    t("CREATE INDEX ix2 ON wi (c3, c9)", "OK:0");
    t("SELECT index_name, COUNT(*) FROM information_schema.statistics WHERE table_name = 'wi' GROUP BY index_name ORDER BY index_name",
      "ix2|2;u10|10");
    t("CREATE INDEX ix17 ON wi (c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c1, c2, c3, c4, c5, c6, c7)", "ERR:Too many columns in the key");
    t("CREATE INDEX ixbad ON wi (c1, nope)", "ERR:Unknown column 'nope'");
    t("DROP TABLE wi", "OK:0");
    // AUD-3: FLOOR / CEIL / DIV / MOD / ABS / CAST esatti per interi oltre 2^53 e decimali lunghi (prima un double)
    t("SELECT FLOOR(9007199254740993), CEIL(-9007199254740993), 9007199254740993 DIV 1, 9007199254740993 DIV 2, "
      "CAST(9007199254740993 AS DECIMAL(30,0))", "9007199254740993|-9007199254740993|9007199254740993|4503599627370496|9007199254740993");
    t("SELECT FLOOR(12345678901234567.8913), CEIL(12345678901234567.8913), FLOOR(-2.5), CEIL(-0.5), "
      "12345678901234567.8913 DIV 3, MOD(12345678901234567.8913, 10), ABS(-12345678901234567.8913)",
      "12345678901234567|12345678901234568|-3|0|4115226300411522|7.8913|12345678901234567.8913");
    t("SELECT CAST(99999999999999999999999999999999999.99 AS DECIMAL(65,2)), CAST('12345678901234567.8913' AS DECIMAL(30,4))",
      "99999999999999999999999999999999999.99|12345678901234567.8913");
    t("SELECT 99.99 % 100, 999999.0 % 1000000.0, -999999.0 % 1000000.0, MOD(99.99, 100)", "99.99|999999.0|-999999.0|99.99");
    t("SELECT (-9223372036854775807 - 1) DIV -1", "ERR:BIGINT value is out of range");
    t("SELECT ABS(-9223372036854775807 - 1)", "ERR:BIGINT value is out of range");
    // CR-B10: un DOUBLE che trabocca è un errore come in MySQL (era NULL), anche -(-2^63)
    t("SELECT -(-9223372036854775807 - 1)", "ERR:BIGINT value is out of range");
    t("SELECT 1e308 * 10", "ERR:DOUBLE value is out of range in '*'");
    t("SELECT 1e308 + 1e308", "ERR:DOUBLE value is out of range");
    t("SELECT 1e308 / 1e-10", "ERR:DOUBLE value is out of range");
    t("SELECT EXP(1000)", "ERR:DOUBLE value is out of range in 'exp'");
    t("SELECT POW(10, 400)", "ERR:DOUBLE value is out of range in 'pow'");
    t("SELECT EXP(0), POW(2, 10), SQRT(-1), 1e308 * 0.5", "1|1024|NULL|5e+307");
    // CR-B10: DATE / DATETIME contro un'espressione calcolata o una colonna dell'altro tipo, come MySQL (era fra testi)
    t("CREATE TABLE tcmp (id INT, t DATETIME, d DATE, KEY (t))", "OK:0");
    t("INSERT INTO tcmp VALUES (1, CONCAT(CURDATE(), ' 00:00:00'), CURDATE()), (2, CONCAT(CURDATE(), ' 10:30:00'), CURDATE() - INTERVAL 1 DAY)", "OK:2");
    t("SELECT id FROM tcmp WHERE t = CURDATE()", "1");
    t("SELECT id FROM tcmp WHERE CURDATE() = t", "1");
    t("SELECT id FROM tcmp WHERE t = CONCAT(CURDATE(), '')", "1");
    t("SELECT id FROM tcmp WHERE t > CURDATE() ORDER BY id", "2");
    t("SELECT id FROM tcmp WHERE d = t", "1");
    t("SELECT id FROM tcmp WHERE t = d", "1");
    t("SELECT id FROM tcmp WHERE d < NOW() ORDER BY id", "1;2");
    t("SELECT id FROM tcmp WHERE d = DATE_SUB(CURDATE(), INTERVAL 1 DAY)", "2");
    t("UPDATE tcmp SET id = id + 10 WHERE t = CURDATE()", "OK:1");
    t("SELECT id FROM tcmp ORDER BY id", "2;11");
    t("DROP TABLE tcmp", "OK:0");
    // AUD-1: un cambio di tipo che fonde valori diversi non crea doppioni nelle chiavi (prima: due righe con PK 7)
    t("CREATE TABLE ak (id VARCHAR(5) PRIMARY KEY, v INT)", "OK:0");
    t("INSERT INTO ak VALUES ('007', 1), ('7', 2)", "OK:2");
    t("ALTER TABLE ak MODIFY id INT", "ERR:Duplicate entry '7' for primary key");
    t("SELECT id FROM ak ORDER BY v", "007;7");
    t("CREATE TABLE au (id INT PRIMARY KEY, code VARCHAR(5) UNIQUE, g INT, h VARCHAR(5), UNIQUE (g, h))", "OK:0");
    t("INSERT INTO au VALUES (1, '01', 1, '1'), (2, '1', 1, '01'), (3, NULL, NULL, NULL), (4, NULL, 2, NULL)", "OK:4");
    t("ALTER TABLE au MODIFY code INT", "ERR:Duplicate entry '1' for unique key");
    t("ALTER TABLE au MODIFY h INT", "ERR:Duplicate entry '1-1' for unique key");
    t("DELETE FROM au WHERE id = 2", "OK:1");
    t("ALTER TABLE au MODIFY code INT", "OK:0");                 // i NULL non sono doppioni
    t("CREATE TABLE ac (id INT PRIMARY KEY, s VARCHAR(5) UNIQUE)", "OK:0");
    t("INSERT INTO ac VALUES (1, 'a'), (2, 'a  ')", "OK:2");
    t("ALTER TABLE ac MODIFY s CHAR(5)", "ERR:Duplicate entry 'a'");
    t("DROP TABLE ak", "OK:0");
    t("DROP TABLE au", "OK:0");
    t("DROP TABLE ac", "OK:0");
    // AUD-2: MODIFY prende tutto il tipo nuovo (tipo dichiarato, UNSIGNED, scala) e controlla le righe
    t("CREATE TABLE an (id INT PRIMARY KEY, a INT(11), p DECIMAL(10,2), u INT, x INT)", "OK:0");
    t("INSERT INTO an VALUES (1, 5, 12.34, -5, 300)", "OK:1");
    t("ALTER TABLE an MODIFY a BIGINT", "OK:0");
    t("INSERT INTO an VALUES (2, 5000000000, 1, 1, 1)", "OK:1");
    t("ALTER TABLE an MODIFY p DECIMAL(10,4)", "OK:0");
    t("INSERT INTO an VALUES (3, 1, 1.2345, 1, 1)", "OK:1");
    t("SELECT p FROM an ORDER BY id", "12.3400;1.0000;1.2345");
    t("ALTER TABLE an MODIFY u INT UNSIGNED", "ERR:out of range");
    t("ALTER TABLE an MODIFY x TINYINT", "ERR:Value 300 is out of range");
    t("UPDATE an SET u = 0, x = 0 WHERE id = 1", "OK:1");
    t("ALTER TABLE an MODIFY u INT UNSIGNED", "OK:0");
    t("ALTER TABLE an MODIFY x TINYINT UNSIGNED", "OK:0");
    t("INSERT INTO an VALUES (4, 1, 1, -1, 1)", "ERR:out of range");
    t("INSERT INTO an VALUES (5, 1, 1, 1, 256)", "ERR:out of range");
    t("SELECT column_type FROM information_schema.columns WHERE table_name = 'an' ORDER BY ordinal_position",
      "int;bigint;decimal(10,4);int unsigned;tinyint unsigned");
    t("CREATE TABLE an2 LIKE an", "OK:0");
    t("INSERT INTO an2 SELECT * FROM an", "OK:3");              // prima: INT(11) dal dump, 5000000000 fuori intervallo
    t("DROP TABLE an2", "OK:0");
    t("DROP TABLE an", "OK:0");
    // ALTER TABLE: MODIFY / CHANGE applicano NOT NULL, NULL e DEFAULT (prima saltati), ADD COLUMN NOT NULL DEFAULT
    // CURRENT_TIMESTAMP riempie le righe esistenti, DROP CHECK
    t("CREATE TABLE alm (id INT PRIMARY KEY, a INT, b VARCHAR(5) NOT NULL, CONSTRAINT ck CHECK (id > 0))", "OK:0");
    t("INSERT INTO alm VALUES (1, NULL, 'x')", "OK:1");
    t("ALTER TABLE alm MODIFY a BIGINT NOT NULL", "ERR:contains NULL");
    t("UPDATE alm SET a = 4", "OK:1");
    t("ALTER TABLE alm MODIFY a BIGINT NOT NULL DEFAULT 5", "OK:0");
    t("ALTER TABLE alm CHANGE b bb VARCHAR(10) NULL DEFAULT 'q'", "OK:0");
    t("SELECT is_nullable, column_default FROM information_schema.columns WHERE table_name = 'alm' AND column_name IN ('a', 'bb') ORDER BY ordinal_position",
      "NO|5;YES|q");
    t("ALTER TABLE alm ADD COLUMN z INT NOT NULL", "ERR:give it a DEFAULT");   // come lo standard (examples/03)
    t("ALTER TABLE alm ADD COLUMN ts DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP", "OK:0");
    t("SELECT ts IS NOT NULL FROM alm", "1");
    t("ALTER TABLE alm DROP CHECK ck", "OK:0");
    t("INSERT INTO alm (id) VALUES (-1)", "OK:1");
    t("DROP TABLE alm", "OK:0");
    // DEFAULT in VALUES e in SET (prima "Unknown column 'DEFAULT'"); una colonna chiamata `default` resta una colonna
    t("CREATE TABLE dfk (id INT PRIMARY KEY AUTO_INCREMENT, y VARCHAR(5) DEFAULT 'd', z INT NOT NULL DEFAULT 7, g INT GENERATED ALWAYS AS (z * 2) STORED)", "OK:0");
    t("INSERT INTO dfk VALUES (DEFAULT, DEFAULT, DEFAULT, DEFAULT), (DEFAULT, 'a', 1, DEFAULT)", "OK:2");
    t("SELECT id, y, z, g FROM dfk ORDER BY id", "1|d|7|14;2|a|1|2");
    t("UPDATE dfk SET y = DEFAULT, z = DEFAULT, g = DEFAULT WHERE id = 2", "OK:1");
    t("SELECT y, z, g FROM dfk WHERE id = 2", "d|7|14");
    t("CREATE TABLE dfc (id INT, `default` INT)", "OK:0");
    t("INSERT INTO dfc VALUES (1, 5)", "OK:1");
    t("UPDATE dfc SET id = `default`", "OK:1");
    t("SELECT id FROM dfc", "5");
    t("DROP TABLE dfc", "OK:0");
    t("DROP TABLE dfk", "OK:0");
    // CHAR senza gli spazi finali, come MySQL
    t("CREATE TABLE chs (id INT PRIMARY KEY, x CHAR(5), UNIQUE (x))", "OK:0");
    t("INSERT INTO chs VALUES (1, 'ab  '), (2, 'abcde   ')", "OK:2");
    t("SELECT CONCAT('[', x, ']'), LENGTH(x) FROM chs ORDER BY id", "[ab]|2;[abcde]|5");
    t("INSERT INTO chs VALUES (3, 'ab')", "ERR:Duplicate");
    t("DROP TABLE chs", "OK:0");
    t("SELECT .5, -.5, 5., .5 + .25", "0.5|-0.5|5|0.75");                   // letterali come li mostra MySQL
    // GROUP BY per posizione come MySQL (prima un numero era una costante: un solo gruppo)
    t("CREATE TABLE gp (id INT PRIMARY KEY, g VARCHAR(5), v INT)", "OK:0");
    t("INSERT INTO gp VALUES (1, 'a', 10), (2, 'a', 20), (3, 'b', 30), (4, 'c', NULL)", "OK:4");
    t("SELECT g, SUM(v) AS s FROM gp GROUP BY 1 ORDER BY 1", "a|30;b|30;c|NULL");
    t("SELECT UPPER(g) AS u, COUNT(*) FROM gp GROUP BY 1 ORDER BY 2 DESC, 1", "A|2;B|1;C|1");
    t("SELECT g, SUM(v) FROM gp GROUP BY 2", "ERR:not allowed in GROUP BY");
    t("SELECT g FROM gp GROUP BY 5", "ERR:Unknown column '5'");
    t("DROP TABLE gp", "OK:0");
    // sottoquery scalare correlata senza righe: NULL (prima una stringa vuota, anche dentro COALESCE)
    t("CREATE TABLE sqa (id INT PRIMARY KEY)", "OK:0");
    t("CREATE TABLE sqb (id INT PRIMARY KEY, aid INT, y INT)", "OK:0");
    t("INSERT INTO sqa VALUES (1), (2)", "OK:2");
    t("INSERT INTO sqb VALUES (10, 1, 5)", "OK:1");
    t("SELECT id, (SELECT MAX(y) FROM sqb WHERE sqb.aid = sqa.id), COALESCE((SELECT MAX(y) FROM sqb WHERE sqb.aid = sqa.id), -1) FROM sqa ORDER BY id",
      "1|5|5;2|NULL|-1");
    t("DROP TABLE sqa", "OK:0");
    t("DROP TABLE sqb", "OK:0");
    // BINARY x e x COLLATE nome come MySQL (prima BINARY era ignorato e COLLATE in un'espressione un errore)
    t("SELECT 'ABC' LIKE BINARY 'abc', 'ABC' LIKE 'abc', 'ABC' LIKE 'abc' COLLATE utf8mb4_bin, BINARY 'a' = 'A', 'a' = 'A' COLLATE utf8mb4_general_ci",
      "0|1|0|0|1");
    // COLLATE sulla colonna (prima ignorata) e tipi dichiarati in SHOW CREATE TABLE / CREATE TABLE LIKE
    t("CREATE TABLE ccol (id INT PRIMARY KEY, s VARCHAR(5) COLLATE utf8mb4_general_ci, n TINYINT, u INT UNSIGNED)", "OK:0");
    t("INSERT INTO ccol VALUES (1, 'A', 1, 1), (2, 'a', 2, 2), (3, 'b', 3, 3)", "OK:3");
    t("SELECT COUNT(*) FROM ccol WHERE s = 'a'", "2");
    t("SELECT COUNT(*) FROM ccol WHERE s = BINARY 'a'", "1");
    t("SELECT s FROM ccol ORDER BY s COLLATE utf8mb4_bin, id", "A;a;b");
    t("CREATE TABLE ccol2 LIKE ccol", "OK:0");
    t("INSERT INTO ccol2 (id, n) VALUES (1, 200)", "ERR:out of range");
    t("INSERT INTO ccol2 (id, s) VALUES (2, 'X')", "OK:1");
    t("SELECT COUNT(*) FROM ccol2 WHERE s = 'x'", "1");
    t("SELECT column_type, collation_name FROM information_schema.columns WHERE table_name = 'ccol2' AND column_name IN ('s', 'n', 'u') ORDER BY ordinal_position",
      "varchar(5)|utf8mb4_general_ci;tinyint|NULL;int unsigned|NULL");
    t("DROP TABLE ccol2", "OK:0");
    t("DROP TABLE ccol", "OK:0");
    // collation cambiata dopo la creazione (P3.13): MODIFY ... COLLATE, ALTER TABLE ... COLLATE, CONVERT TO
    t("CREATE TABLE cm (id INT PRIMARY KEY, a VARCHAR(10) UNIQUE)", "OK:0");
    t("INSERT INTO cm VALUES (1, 'x'), (2, 'X')", "OK:2");
    t("ALTER TABLE cm MODIFY a VARCHAR(10) COLLATE utf8mb4_general_ci", "ERR:Duplicate entry");
    t("DELETE FROM cm WHERE id = 2", "OK:1");
    t("ALTER TABLE cm MODIFY a VARCHAR(10) COLLATE utf8mb4_general_ci", "OK:0");
    t("INSERT INTO cm VALUES (3, 'X')", "ERR:Duplicate entry");
    t("SELECT COUNT(*) FROM cm WHERE a = 'X'", "1");
    t("ALTER TABLE cm MODIFY a VARCHAR(10)", "OK:0");                       // ridefinizione completa: torna al default
    t("INSERT INTO cm VALUES (3, 'X')", "OK:1");
    t("CREATE TABLE cu (id INT, b VARCHAR(5))", "OK:0");
    t("INSERT INTO cu VALUES (1, 'q')", "OK:1");
    t("ALTER TABLE cu COLLATE utf8mb4_unicode_ci", "OK:0");                  // solo il default delle colonne nuove
    t("ALTER TABLE cu ADD c VARCHAR(5)", "OK:0");
    t("UPDATE cu SET c = 'q'", "OK:1");
    t("SELECT COUNT(*) FROM cu WHERE b = 'Q'", "0");
    t("SELECT COUNT(*) FROM cu WHERE c = 'Q'", "1");
    t("SELECT column_name, collation_name FROM information_schema.columns WHERE table_name = 'cu' AND column_name <> 'id' ORDER BY ordinal_position",
      "b|utf8mb4_bin;c|utf8mb4_unicode_ci");
    t("CREATE TABLE cw (k VARCHAR(5) PRIMARY KEY)", "OK:0");
    t("INSERT INTO cw VALUES ('a'), ('A')", "OK:2");
    t("ALTER TABLE cw CONVERT TO CHARACTER SET utf8mb4 COLLATE utf8mb4_general_ci", "ERR:Cannot change the collation");
    t("DELETE FROM cw WHERE k = 'A'", "OK:1");
    t("ALTER TABLE cw CONVERT TO CHARACTER SET utf8mb4", "OK:0");
    t("SELECT COUNT(*) FROM cw WHERE k = 'A'", "1");
    t("SELECT table_collation FROM information_schema.tables WHERE table_name = 'cw'", "utf8mb4_general_ci");
    // set di caratteri coerente con la collation (prima una tabella latin1 risultava utf8mb4)
    t("CREATE TABLE cl (a VARCHAR(5), b VARCHAR(5) COLLATE latin1_bin) DEFAULT CHARSET=latin1", "OK:0");
    t("SELECT column_name, character_set_name, collation_name FROM information_schema.columns WHERE table_name = 'cl' ORDER BY ordinal_position",
      "a|latin1|latin1_swedish_ci;b|latin1|latin1_bin");
    t("DROP TABLE cm", "OK:0");
    t("DROP TABLE cu", "OK:0");
    t("DROP TABLE cw", "OK:0");
    t("DROP TABLE cl", "OK:0");
    // limiti dei tipi interi su ogni percorso di scrittura (prima INSERT ... VALUES li saltava)
    t("CREATE TABLE ir (n TINYINT, s SMALLINT UNSIGNED, u INT UNSIGNED)", "OK:0");
    t("INSERT INTO ir (n) VALUES (200)", "ERR:out of range");
    t("INSERT INTO ir (n) VALUES ('-129')", "ERR:out of range");
    t("INSERT INTO ir (s) VALUES (65536)", "ERR:out of range");
    t("INSERT INTO ir (u) VALUES (4294967296)", "ERR:out of range");
    t("INSERT INTO ir VALUES (-128, 65535, 4294967295)", "OK:1");
    t("UPDATE ir SET u = u + 1", "ERR:out of range");
    t("SELECT * FROM ir", "-128|65535|4294967295");
    t("DROP TABLE ir", "OK:0");
    // COUNT(DISTINCT a, b) come MySQL: combinazioni distinte, righe con un NULL escluse
    t("CREATE TABLE cd (id INT PRIMARY KEY, g VARCHAR(5), v INT)", "OK:0");
    t("INSERT INTO cd VALUES (1, 'a', 10), (2, 'a', 10), (3, 'b', 30), (4, 'b', NULL), (5, NULL, 50), (6, 'a', 1)", "OK:6");
    t("SELECT COUNT(DISTINCT g), COUNT(DISTINCT g, v), COUNT(DISTINCT v, g, id) FROM cd", "2|3|4");
    t("SELECT g, COUNT(DISTINCT g, v) FROM cd WHERE g IS NOT NULL GROUP BY g ORDER BY g", "a|2;b|1");
    t("SELECT SUM(DISTINCT v, g) FROM cd", "ERR:exactly one argument");
    t("DROP TABLE cd", "OK:0");
    t("SELECT ORD('a'), ORD('\xc3\xa0'), ASCII('\xc3\xa0'), ORD('')", "97|50080|195|0");
    // CAST AS UNSIGNED come MySQL: i negativi modulo 2^64, il testo fino a 2^64 - 1
    t("SELECT CAST(-1 AS UNSIGNED), CAST('-1' AS UNSIGNED), CAST('18446744073709551615' AS UNSIGNED), CAST(-1.5 AS SIGNED), CAST(1e30 AS SIGNED)",
      "18446744073709551615|18446744073709551615|18446744073709551615|-2|9223372036854775807");
    // INSERT(str, pos, len, new): funzione di testo di MySQL (CR-B9)
    t("SELECT INSERT('Quadratic', 3, 4, 'What'), INSERT('Quadratic', -1, 4, 'What'), INSERT('Quadratic', 3, 100, 'What')",
      "QuWhattic|Quadratic|QuWhat");
    t("SELECT INSERT('\xc3\xa0" "bc', 2, 1, 'X'), INSERT('abc', 4, 1, 'z'), INSERT('abc', 3, 0, 'z'), INSERT(NULL, 1, 1, 'a')",
      "\xc3\xa0" "Xc|abc|abzc|NULL");
    t("CREATE VIEW vins AS SELECT INSERT(x, 1, 1, 'J') AS y FROM li", "OK:0");
    t("SHOW CREATE VIEW vins", "vins|CREATE VIEW `vins` AS SELECT INSERT(x, 1, 1, 'J') AS y FROM li|utf8mb4|utf8mb4_general_ci");
    t("DROP VIEW vins", "OK:0");
    t("DROP TABLE li", "OK:0");
    // manutenzione delle tabelle (come MySQL / phpMyAdmin)
    t("CREATE TABLE mp (id INT PRIMARY KEY, nome VARCHAR(10) NOT NULL)", "OK:0");
    t("CREATE TABLE mc (id INT PRIMARY KEY, p INT REFERENCES mp(id))", "OK:0");
    t("INSERT INTO mp VALUES (1, 'a'), (2, 'b')", "OK:2");
    t("INSERT INTO mc VALUES (10, 1), (11, 2), (12, NULL)", "OK:3");
    t("CHECK TABLE mp, mc", "mp|check|status|OK (2 rows);mc|check|status|OK (3 rows)");
    t("ANALYZE TABLE mc", "mc|analyze|status|OK (3 rows)");
    t("REPAIR TABLE mp", "mp|repair|status|OK (2 rows)");
    t("OPTIMIZE TABLE mp", "#1");
    t("CHECK TABLE nessuna", "nessuna|check|Error|Table doesn't exist");
    t("CHECK TABLE mc EXTENDED", "mc|check|status|OK (3 rows)");
    t("DROP TABLE mc", "OK:0");
    t("DROP TABLE mp", "OK:0");
    t("SELECT TRUE + TRUE, FALSE FROM n WHERE id = 1", "2|0");

    // ── funzioni ──
    t("SELECT UPPER(s), LOWER(s), LENGTH(s), CHAR_LENGTH('città') FROM n WHERE id = 1", "HELLO|hello|5|5");
    t("SELECT CONCAT(s, '-', id), CONCAT(s, NULL), CONCAT_WS(',', 'a', NULL, 'b') FROM n WHERE id = 1", "Hello-1|NULL|a,b");
    t("SELECT SUBSTRING(s, 2, 3), SUBSTR(s, -2), LEFT(s, 2), RIGHT(s, 3), REPLACE(s, 'l', 'L') FROM n WHERE id = 1", "ell|lo|He|llo|HeLLo");
    t("SELECT TRIM('  x  '), LTRIM('  x'), RTRIM('x  '), REVERSE('abc') FROM n WHERE id = 1", "x|x|x|cba");
    t("SELECT ABS(-4), ROUND(2.5), ROUND(-2.5), ROUND(3.14159, 2), FLOOR(-1.5), CEIL(1.2), MOD(7, 3), MOD(7, 0) FROM n WHERE id = 1",
      "4|3|-3|3.14|-2|2|1|NULL");
    t("SELECT COALESCE(a, b, 0), IFNULL(s, 'none'), NULLIF(b, 0), IF(a > 0, 'pos', 'neg') FROM n ORDER BY id",
      "7|Hello|2|pos;-3|none|NULL|neg;4|abc|4|neg");
    t("SELECT POWER(2, 10), SQRT(16), SIGN(-3) FROM n WHERE id = 1", "1024|4|-1");
    t("SELECT YEAR('2024-03-09'), MONTH('2024-03-09'), DAY('2024-03-09') FROM n WHERE id = 1", "2024|3|9");
    t("SELECT LENGTH(NOW()), LENGTH(CURDATE()) FROM n WHERE id = 1", "19|10");
    t("SELECT NOSUCH(a) FROM n", "ERR:Unknown function");
    t("SELECT UPPER(a, b) FROM n", "ERR:Wrong number of arguments");

    // ── colonne, alias, ordinamento, LIMIT ──
    cols("SELECT id, a + b AS total, a * 1.5, s FROM n", "id|total|a * 1.5|s", "INT|INT|DECIMAL|VARCHAR");
    t("SELECT id, a + b AS total FROM n ORDER BY total DESC", "1|9;2|-3;3|NULL");   // NULL in fondo con DESC
    t("SELECT id FROM n ORDER BY 1 DESC", "3;2;1");
    t("SELECT id, s FROM n ORDER BY s IS NULL, s", "1|Hello;3|abc;2|NULL");
    t("SELECT id FROM n ORDER BY id LIMIT 1 OFFSET 1", "2");
    t("SELECT id FROM n ORDER BY id LIMIT 1, 2", "2;3");
    t("SELECT id FROM n ORDER BY id LIMIT 0", "");
    // arrotondamenti come MySQL: a metà lontano dallo zero, anche sotto l'unità (prima ROUND(-0.5) = 1)
    t("SELECT ROUND(-0.5), ROUND(-0.05, 1), ROUND(-0.4), ROUND(-1.5), ROUND(0 - 0.5)", "-1|-0.1|0|-2|-1");
    t("SELECT FORMAT(0.5, 0), FORMAT(2.5, 0), FORMAT(1.005, 2), FORMAT(-0.5, 0), FORMAT(1234567.891, 2)", "1|3|1.01|-1|1,234,567.89");
    // CR-A4: numeri oltre 2^31 (prima atoi a 32 bit): l'idioma di MySQL "dalla riga N alla fine"
    t("SELECT id FROM n ORDER BY id LIMIT 1, 18446744073709551615", "2;3");
    t("SELECT id FROM n ORDER BY id LIMIT 18446744073709551615 OFFSET 2", "3");
    t("SELECT id FROM n ORDER BY id LIMIT 2147483648", "1;2;3");
    t("SELECT id FROM n ORDER BY id LIMIT 4294967298", "1;2;3");
    t("SELECT id FROM n ORDER BY id LIMIT 4294967297, 2", "");
    t("SELECT id FROM n ORDER BY id OFFSET 1 ROWS FETCH FIRST 99999999999 ROWS ONLY", "2;3");
    t("CREATE TABLE toolong (v VARCHAR(4294967297))", "ERR:Column length too big");
    t("SELECT ID, S FROM N WHERE Id = 1", "1|Hello");                   // nomi senza maiuscole/minuscole
    t("SELECT nope FROM n", "ERR:Unknown column 'nope'");
    t("SELECT id FROM n ORDER BY 9", "ERR:out of range");

    // ── aggregati e gruppi ──
    t("CREATE TABLE sales (id INT PRIMARY KEY AUTO_INCREMENT, region VARCHAR(10), product VARCHAR(10), qty INT, price DECIMAL)", "OK:0");
    t("INSERT INTO sales (region, product, qty, price) VALUES ('north','pen',10,1.5), ('north','ink',2,10.25), "
      "('south','pen',5,1.5), ('south','pen',1,1.5), ('east','ink',NULL,9.5)", "OK:5");
    t("SELECT COUNT(*), COUNT(qty), SUM(qty), MIN(price), MAX(price) FROM sales", "5|4|18|1.5|10.25");
    t("SELECT region, SUM(qty * price) AS revenue FROM sales GROUP BY region ORDER BY revenue DESC",
      "north|35.50;south|9.0;east|NULL");
    t("SELECT region, COUNT(*) AS n FROM sales GROUP BY region HAVING n > 1 ORDER BY region", "north|2;south|2");
    t("SELECT product, COUNT(DISTINCT region) FROM sales GROUP BY product ORDER BY product", "ink|2;pen|2");
    t("SELECT UPPER(region) AS r, AVG(qty) FROM sales GROUP BY r ORDER BY r", "EAST|NULL;NORTH|6.0000;SOUTH|3.0000");
    t("SELECT COUNT(*), SUM(qty), AVG(qty) FROM sales WHERE qty > 100", "0|NULL|NULL");
    t("SELECT region FROM sales GROUP BY region HAVING SUM(qty) >= 6 ORDER BY region", "north;south");
    t("SELECT SUM(qty) FROM sales WHERE SUM(qty) > 1", "ERR:not allowed in WHERE");
    t("SELECT SUM(MAX(qty)) FROM sales", "ERR:cannot be nested");
    t("SELECT DISTINCT region, product FROM sales ORDER BY region, product", "east|ink;north|ink;north|pen;south|pen");
    t("SELECT * FROM sales ORDER BY price DESC, id LIMIT 2", "2|north|ink|2|10.25;5|east|ink|NULL|9.5");
    cols("SELECT region, COUNT(*), AVG(qty), MAX(price), SUM(qty) FROM sales GROUP BY region",
         "region|COUNT(*)|AVG(qty)|MAX(price)|SUM(qty)", "VARCHAR|INT|DECIMAL|DECIMAL|INT");

    // ── JOIN ──
    t("CREATE TABLE customers (id INT PRIMARY KEY, name VARCHAR(20), city VARCHAR(20))", "OK:0");
    t("CREATE TABLE orders (id INT PRIMARY KEY, customer_id INT, total FLOAT)", "OK:0");
    t("INSERT INTO customers VALUES (1,'Ada','Roma'), (2,'Bob','Milano'), (3,'Cy',NULL)", "OK:3");
    t("INSERT INTO orders VALUES (10,1,50), (11,1,25.5), (12,2,100), (13,9,1)", "OK:4");
    t("SELECT c.name, o.total FROM customers c JOIN orders o ON o.customer_id = c.id ORDER BY o.id",
      "Ada|50;Ada|25.5;Bob|100");
    t("SELECT c.name, o.id FROM customers c LEFT JOIN orders o ON o.customer_id = c.id ORDER BY c.id, o.id",
      "Ada|10;Ada|11;Bob|12;Cy|NULL");
    t("SELECT c.name, o.id FROM customers c RIGHT JOIN orders o ON o.customer_id = c.id ORDER BY o.id",
      "Ada|10;Ada|11;Bob|12;NULL|13");
    t("SELECT c.name, o.id FROM customers c JOIN orders o ON o.customer_id = c.id AND o.total > 30 ORDER BY o.id",
      "Ada|10;Bob|12");
    t("SELECT c.name FROM customers c JOIN orders o ON o.total > c.id * 40 ORDER BY c.id, o.id", "Ada;Ada;Bob");
    t("SELECT c.name, o.id FROM customers c JOIN orders o ON o.customer_id = c.id WHERE o.total < 60 AND c.city = 'Roma' ORDER BY o.id",
      "Ada|10;Ada|11");
    t("SELECT c.name, o.id FROM customers c JOIN orders o ON o.customer_id = c.id WHERE o.total > 90 OR c.name LIKE 'A%' ORDER BY o.id",
      "Ada|10;Ada|11;Bob|12");
    t("SELECT c.name, COUNT(o.id) AS n, SUM(o.total) FROM customers c LEFT JOIN orders o ON o.customer_id = c.id GROUP BY c.name ORDER BY c.name",
      "Ada|2|75.5;Bob|1|100;Cy|0|NULL");
    t("SELECT COUNT(*) FROM customers, orders", "12");
    t("SELECT COUNT(*) FROM customers CROSS JOIN orders", "12");
    t("SELECT a.name, b.name FROM customers a JOIN customers b ON b.id = a.id + 1 ORDER BY a.id", "Ada|Bob;Bob|Cy");
    t("SELECT id FROM customers c JOIN orders o ON o.customer_id = c.id", "ERR:ambiguous");
    t("SELECT x.id FROM customers c", "ERR:Unknown table 'x'");
    t("SELECT * FROM customers JOIN customers ON 1 = 1", "ERR:used twice");
    t("SELECT * FROM customers c LEFT JOIN orders o", "ERR:need ON, USING or NATURAL");
    cols("SELECT * FROM customers c JOIN orders o ON o.customer_id = c.id LIMIT 1",
         "c.id|c.name|c.city|o.id|o.customer_id|o.total", "INT|VARCHAR|VARCHAR|INT|INT|FLOAT");
    t("CREATE TABLE items (order_id INT, sku VARCHAR(10))", "OK:0");
    t("INSERT INTO items VALUES (10,'A'), (10,'B'), (12,'C')", "OK:3");
    t("SELECT c.name, i.sku FROM customers c JOIN orders o ON o.customer_id = c.id JOIN items i ON i.order_id = o.id ORDER BY i.sku",
      "Ada|A;Ada|B;Bob|C");

    // ── viste ──
    t("CREATE VIEW romans AS SELECT id, name FROM customers WHERE city = 'Roma'", "OK:0");
    t("SELECT * FROM romans", "1|Ada");
    t("CREATE VIEW big AS SELECT customer_id, SUM(total) AS spent FROM orders GROUP BY customer_id", "OK:0");
    t("SELECT customer_id FROM big WHERE spent > 60 ORDER BY spent DESC", "2;1");
    t("SELECT c.name, b.spent FROM customers c JOIN big b ON b.customer_id = c.id ORDER BY b.spent", "Ada|75.5;Bob|100");
    t("CREATE VIEW top AS SELECT * FROM big WHERE spent >= 100", "OK:0");
    t("SELECT * FROM top", "2|100");
    t("CREATE VIEW customers AS SELECT 1 FROM orders", "ERR:already exists");
    t("CREATE VIEW bad AS DELETE FROM orders", "ERR:must be defined by a SELECT");
    t("INSERT INTO romans VALUES (5, 'x')", "ERR:Cannot INSERT into a view");

    // ── INSERT ──
    t("CREATE TABLE p (id INT PRIMARY KEY AUTO_INCREMENT, name VARCHAR(10) NOT NULL, qty INT DEFAULT 5, created VARCHAR(30))", "OK:0");
    t("INSERT INTO p (name) VALUES ('a'), ('b')", "OK:2");
    t("INSERT INTO p (id, name) VALUES (10, 'c')", "OK:1");
    t("INSERT INTO p (name, qty) VALUES ('d', 1 + 1)", "OK:1");
    t("SELECT id, name, qty FROM p ORDER BY id", "1|a|5;2|b|5;10|c|5;11|d|2");
    t("INSERT INTO p (name) VALUES ('e'), (NULL)", "ERR:cannot be NULL");
    t("INSERT INTO p (id, name) VALUES (20, 'x'), (20, 'y')", "ERR:Duplicate entry '20'");
    t("INSERT INTO p (id, name) VALUES (21, 'x'), (1, 'y')", "ERR:Duplicate entry '1'");
    t("SELECT COUNT(*) FROM p", "4");                                   // nessuna riga dei batch falliti
    t("INSERT INTO p (name, created) VALUES ('now', NOW())", "OK:1");
    t("SELECT LENGTH(created) FROM p WHERE name = 'now'", "19");
    t("INSERT INTO p (name, name) VALUES ('a', 'b')", "ERR:listed twice");
    t("INSERT INTO p (name) VALUES ('a', 'b')", "ERR:Column count");
    t("INSERT INTO p (name) VALUES (qty)", "ERR:Unknown column 'qty' in VALUES");
    t("INSERT INTO p (name) VALUES ('a'), ('b', 'c')", "ERR:same number of values");

    // ── UPDATE ──
    t("CREATE TABLE u (id INT PRIMARY KEY, x INT, y INT, label VARCHAR(5))", "OK:0");
    t("INSERT INTO u VALUES (1, 10, 20, 'a'), (2, 30, 40, 'b'), (3, 50, 60, 'c')", "OK:3");
    t("UPDATE u SET x = y, y = x WHERE id = 1", "OK:1");                 // valori della riga prima della modifica
    t("SELECT x, y FROM u WHERE id = 1", "20|10");
    t("UPDATE u SET x = x + 1, label = CONCAT(label, '!')", "OK:3");
    t("SELECT x, label FROM u ORDER BY id", "21|a!;31|b!;51|c!");
    t("UPDATE u SET id = id + 1", "OK:3");                              // nessun falso duplicato
    t("SELECT id FROM u ORDER BY id", "2;3;4");
    t("UPDATE u SET id = 2 WHERE id = 4", "ERR:Duplicate entry '2'");
    t("UPDATE u SET id = 9", "ERR:Duplicate entry '9'");
    t("UPDATE u SET x = 'abc' WHERE id = 2", "ERR:expects an integer");
    t("UPDATE u SET label = 'toolong' WHERE id = 2", "ERR:too long");
    t("SELECT id, x, label FROM u ORDER BY id", "2|21|a!;3|31|b!;4|51|c!");   // invariato dopo gli errori
    t("UPDATE u SET nope = 1", "ERR:Unknown column 'nope' in SET");
    t("UPDATE u SET x = NULL WHERE id = 2", "OK:1");
    t("UPDATE u SET id = NULL WHERE id = 2", "ERR:cannot be NULL");

    // ── DELETE e indici ──
    t("DELETE FROM u WHERE id = 3", "OK:1");
    t("SELECT id FROM u ORDER BY id", "2;4");
    t("INSERT INTO u VALUES (3, 0, 0, 'z')", "OK:1");                   // la chiave liberata si riusa
    t("DELETE FROM u WHERE x IS NULL OR label = 'z'", "OK:2");
    t("SELECT id FROM u", "4");
    t("CREATE INDEX ix_label ON u (label)", "OK:0");
    t("INSERT INTO u VALUES (5, 1, 1, 'c!'), (6, 1, 1, 'q')", "OK:2");
    t("SELECT id FROM u WHERE label = 'c!' ORDER BY id", "4;5");
    t("UPDATE u SET label = 'w' WHERE id = 4", "OK:1");
    t("SELECT id FROM u WHERE label = 'c!'", "5");
    t("SELECT id FROM u WHERE label = 'w'", "4");
    t("CREATE INDEX ix_bad ON u (nope)", "ERR:Unknown column");
    t("CREATE INDEX ix_label ON u (x)", "ERR:already exists");

    // ── transazioni: gli indici seguono il ROLLBACK ──
    t("BEGIN", "OK:0");
    t("INSERT INTO u VALUES (100, 1, 1, 'r')", "OK:1");
    t("ROLLBACK", "OK:0");
    t("SELECT COUNT(*) FROM u WHERE id = 100", "0");
    t("INSERT INTO u VALUES (100, 1, 1, 'r')", "OK:1");
    t("SELECT label FROM u WHERE id = 100", "r");
    // sintassi di MySQL: START TRANSACTION, WORK, ROLLBACK TO SAVEPOINT
    t("START TRANSACTION READ WRITE", "OK:0");
    t("INSERT INTO u VALUES (101, 1, 1, 's')", "OK:1");
    t("SAVEPOINT a", "OK:0");
    t("INSERT INTO u VALUES (102, 1, 1, 's')", "OK:1");
    t("ROLLBACK WORK TO SAVEPOINT a", "OK:0");
    t("COMMIT WORK", "OK:0");
    t("SELECT COUNT(*) FROM u WHERE id IN (101, 102)", "1");
    t("DELETE FROM u WHERE id = 101", "OK:1");

    // ── EXPLAIN ──
    t("EXPLAIN SELECT * FROM u WHERE id = 4",
      "1|Index lookup|u using u.id (in-memory index)|1;2|Filter|WHERE id = 4 (on u, before the joins)|1;3|Projection|id, x, y, label|1");
    t("EXPLAIN DELETE FROM u", "ERR:EXPLAIN works with SELECT");
    {
        tests++;
        QueryResult* r = db_execute("EXPLAIN SELECT c.name, SUM(o.total) FROM customers c JOIN orders o ON o.customer_id = c.id "
                                    "WHERE o.total > 1 GROUP BY c.name ORDER BY c.name LIMIT 5");
        char got[4096];
        if (r && r->success) render(r, got, sizeof(got)); else snprintf(got, sizeof(got), "ERR");
        if (!strstr(got, "Table scan") || !strstr(got, "Hash join") || !strstr(got, "Filter|WHERE o.total > 1") ||
            !strstr(got, "Aggregate|c.name") || !strstr(got, "Sort|c.name") || !strstr(got, "Limit|5 rows")) {
            failed++;
            printf("FAIL %d: EXPLAIN plan\n   got: %s\n", tests, got);
        }
        db_result_free(r);
    }

    // ── P1.9: decimali esatti e BIGINT UNSIGNED (come MySQL 8) ──
    t("SELECT 0.10 + 0.20 = 0.30, 0.1 + 0.2, 1.5 * 2, 2.50 - 1, 3.0 / 2, 1.0 * 1.0, ROUND(150.000, 2), ROUND(150, 2)",
      "1|0.3|3.0|1.50|1.50000|1.00|150.00|150");
    t("CREATE TABLE dz (id INT PRIMARY KEY, a DECIMAL(20,2), u BIGINT UNSIGNED)", "OK:0");
    t("INSERT INTO dz VALUES (1, 12345678901234567.89, 1), (2, 0.01, 18446744073709551615)", "OK:2");
    t("SELECT SUM(a), AVG(a), MIN(a), MAX(a), SUM(a) * 2 FROM dz",
      "12345678901234567.90|6172839450617283.950000|0.01|12345678901234567.89|24691357802469135.80");
    cols("SELECT SUM(a) FROM dz", "SUM(a)", "DECIMAL");
    t("SELECT a FROM dz ORDER BY a DESC", "12345678901234567.89;0.01");
    t("SELECT u, u + 0 FROM dz WHERE u > 9223372036854775807", "18446744073709551615|18446744073709551615");
    t("INSERT INTO dz VALUES (3, 1, -1)", "ERR:out of range");
    t("INSERT INTO dz VALUES (4, 1, 18446744073709551616)", "ERR:out of range");
    t("SELECT a, COUNT(*) FROM (SELECT 1.50 AS a UNION ALL SELECT 1.5 UNION ALL SELECT 1.500) x GROUP BY a", "1.50|3");
    t("SELECT TRUNCATE(-1.999, 2), ROUND(-2.5), ROUND(2.675, 2), ROUND(14.5, -1), 12345678901234567.89 % 10", "-1.99|-3|2.68|10|7.89");
    t("DROP TABLE dz", "OK:0");

    // ── P1.13: statistiche, indice o scansione, ordine dei join, stime, EXPLAIN FORMAT=JSON ──
    {
        t("CREATE TABLE sk (id INT PRIMARY KEY, k INT, v INT)", "OK:0");
        t("CREATE INDEX ik ON sk (k)", "OK:0");
        t("INSERT INTO sk SELECT x, CASE WHEN x <= 9000 THEN 1 ELSE x END, x % 7 FROM GENERATE_SERIES(1, 10000) AS g(x)", "OK:10000");
        t("ANALYZE TABLE sk", "sk|analyze|status|OK (10000 rows)");
        // tabella storta: k = 1 in 9000 righe su 10000 → scansione; k = 9500 (una riga) → indice
        t("EXPLAIN SELECT id FROM sk WHERE k = 1",
          "1|Table scan|sk (about 10000 rows; the index on k finds 9000, too many: reading every page in order is cheaper)|10000;"
          "2|Filter|WHERE k = 1 (on sk, before the joins)|9000;3|Projection|id|9000");
        t("EXPLAIN SELECT id FROM sk WHERE k = 9500", "1|Index lookup|sk using sk.k (in-memory index)|1;2|Filter|WHERE k = 9500 (on sk, before the joins)|1;3|Projection|id|1");
        t("SELECT COUNT(*), SUM(id) FROM sk WHERE k = 1", "9000|40504500");
        // stima dall'istogramma: v = 3 AND id > 5000 → 714 (le righe vere sono 715)
        t("EXPLAIN SELECT id FROM sk WHERE v = 3 AND id > 5000",
          "1|Table scan|sk (about 10000 rows; the index on id finds 5001, too many: reading every page in order is cheaper)|10000;2|Filter|WHERE v = 3 AND id > 5000 (on sk, before the joins)|714;3|Projection|id|714");
        // colonna senza indice per prima: la ricerca usa comunque l'indice di k (prima: scansione completa)
        t("EXPLAIN SELECT id FROM sk WHERE v = 3 AND k = 9500", "1|Index lookup|sk using sk.k (in-memory index)|1;2|Filter|WHERE v = 3 AND k = 9500 (on sk, before the joins)|1;3|Projection|id|1");
        t("SELECT COUNT(*) FROM sk WHERE v = 1 AND k = 9500", "1");
        t("SELECT COUNT(*) FROM sk WHERE v = 3 AND k = 1", "1286");
        t("SELECT COUNT(*), SUM(id) FROM sk WHERE v = 3", "1429|7146429");
        // filtri veloci sui byte della riga (colonna intera <op> intero): NULL, negativi, BIGINT, operandi girati, colonne
        // dopo testi di lunghezza variabile e NULL, e un OR che torna alla strada solita
        t("CREATE TABLE fp (id INT PRIMARY KEY, t VARCHAR(20), a INT, c TEXT, b BIGINT, d INT)", "OK:0");
        t("INSERT INTO fp SELECT x, CONCAT('x', x), CASE WHEN x % 10 = 0 THEN NULL ELSE x % 7 - 3 END, "
          "CASE WHEN x % 3 = 0 THEN NULL ELSE REPEAT('z', x % 50) END, x * 10000000000, x % 5 FROM GENERATE_SERIES(1, 1000) AS g(x)", "OK:1000");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE a = -3", "128|63721");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE -3 = a AND d <> 0", "114|56861");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE b > 5000000000000", "500|375250");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE a < 0 AND b <= 2000000000000", "78|7743");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE a <> 1", "771|385567");
        t("SELECT COUNT(*) FROM fp WHERE a <> 1", "771");
        t("SELECT id FROM fp WHERE d = 4 AND a < 0 ORDER BY id LIMIT 3", "9;14;29");
        t("SELECT d, COUNT(*) FROM fp WHERE a >= 2 GROUP BY d ORDER BY d", "0|29;1|57;2|57;3|57;4|57");
        t("SELECT COUNT(*), SUM(id) FROM fp WHERE a = 1 OR d = 2", "301|150207");
        // tre tabelle: lo stesso ordine (la più selettiva prima) comunque scritto il join; stime entro 2x
        t("CREATE TABLE jb (id INT PRIMARY KEY, m INT, a INT)", "OK:0");
        t("CREATE TABLE jm (id INT PRIMARY KEY, s INT, b INT)", "OK:0");
        t("CREATE TABLE js (id INT PRIMARY KEY, c INT)", "OK:0");
        t("INSERT INTO jb SELECT x, x % 1000, x % 10 FROM GENERATE_SERIES(1, 20000) AS g(x)", "OK:20000");
        t("INSERT INTO jm SELECT x, x % 20, x FROM GENERATE_SERIES(1, 1000) AS g(x)", "OK:1000");
        t("INSERT INTO js SELECT x, x FROM GENERATE_SERIES(1, 20) AS g(x)", "OK:20");
        t("ANALYZE TABLE jb, jm, js", "jb|analyze|status|OK (20000 rows);jm|analyze|status|OK (1000 rows);js|analyze|status|OK (20 rows)");
        const char* plan3 = "1|Table scan|js (about 20 rows)|20;2|Filter|WHERE js.c < 3 (on js, before the joins)|2;"
                            "3|Table scan|jm (about 1000 rows)|1000;4|Hash join|INNER JOIN jm ON jm.s = js.id|125;"
                            "5|Table scan|jb (about 20000 rows)|20000;6|Hash join|INNER JOIN jb ON jb.m = jm.id|2500;"
                            "7|Aggregate|all rows as one group|1;8|Projection|COUNT(*)|1";
        t("EXPLAIN SELECT COUNT(*) FROM jb JOIN jm ON jb.m = jm.id JOIN js ON jm.s = js.id WHERE js.c < 3", plan3);
        t("EXPLAIN SELECT COUNT(*) FROM js JOIN jm ON jm.s = js.id JOIN jb ON jb.m = jm.id WHERE js.c < 3", plan3);
        t("EXPLAIN SELECT COUNT(*) FROM jm, jb, js WHERE jb.m = jm.id AND jm.s = js.id AND js.c < 3", plan3);
        t("SELECT COUNT(*) FROM jb JOIN jm ON jb.m = jm.id JOIN js ON jm.s = js.id WHERE js.c < 3", "2000");
        {   // EXPLAIN ANALYZE: ogni stima entro 2x delle righe vere (l'ultima riga ha il tempo: non si confronta)
            tests++;
            QueryResult* r = db_execute("EXPLAIN ANALYZE SELECT COUNT(*) FROM jb JOIN jm ON jb.m = jm.id JOIN js ON jm.s = js.id WHERE js.c < 3");
            char got[4096] = "";
            if (r && r->success) render(r, got, sizeof(got));
            const char* want = "1|Table scan|js (about 20 rows)|20|20;2|Filter|WHERE js.c < 3 (on js, before the joins)|2|2;"
                               "3|Table scan|jm (about 1000 rows)|1000|1000;4|Hash join|INNER JOIN jm ON jm.s = js.id|125|100;"
                               "5|Table scan|jb (about 20000 rows)|20000|20000;6|Hash join|INNER JOIN jb ON jb.m = jm.id|2500|2000;"
                               "7|Aggregate|all rows as one group|1|1;8|Projection|COUNT(*)|1|1;9|Result|1 rows in ";
            if (strncmp(got, want, strlen(want))) { failed++; printf("FAIL %d: EXPLAIN ANALYZE estimates\n   got: %s\n", tests, got); }
            db_result_free(r);
        }
        // SELECT * dopo il riordino: colonne nell'ordine scritto, stessi nomi
        cols("SELECT * FROM jb JOIN jm ON jb.m = jm.id JOIN js ON jm.s = js.id WHERE js.c < 2 LIMIT 1",
             "jb.id|jb.m|jb.a|jm.id|jm.s|jm.b|js.id|js.c", "INT|INT|INT|INT|INT|INT|INT|INT");
        t("SELECT * FROM jb JOIN jm ON jb.m = jm.id JOIN js ON jm.s = js.id WHERE js.c < 2 ORDER BY jb.id LIMIT 2", "1|1|1|1|1|1|1|1;21|21|1|21|1|21|1|1");
        // num_rows esatto dopo un ROLLBACK (prima: le righe annullate restavano contate)
        t("BEGIN", "OK:0");
        t("INSERT INTO js SELECT x, x FROM GENERATE_SERIES(100, 599) AS g(x)", "OK:500");
        t("DELETE FROM js WHERE id <= 10", "OK:10");
        t("ROLLBACK", "OK:0");
        t("EXPLAIN SELECT * FROM js", "1|Table scan|js (about 20 rows)|20;2|Projection|id, c|20");
        t("EXPLAIN FORMAT=JSON SELECT id FROM sk WHERE k = 9500",
          "{\"query_plan\": [{\"step\": 1, \"depth\": 0, \"operation\": \"Index lookup\", \"details\": \"sk using sk.k (in-memory index)\", \"estimated_rows\": 1}, "
          "{\"step\": 2, \"depth\": 0, \"operation\": \"Filter\", \"details\": \"WHERE k = 9500 (on sk, before the joins)\", \"estimated_rows\": 1}, "
          "{\"step\": 3, \"depth\": 0, \"operation\": \"Projection\", \"details\": \"id\", \"estimated_rows\": 1}]}");
        t("EXPLAIN FORMAT=XML SELECT 1", "ERR:Expected FORMAT = JSON");
        t("DROP TABLE sk", "OK:0"); t("DROP TABLE jb", "OK:0"); t("DROP TABLE jm", "OK:0"); t("DROP TABLE js", "OK:0");
    }

    // ── DDL ──
    t("CREATE TABLE d1 (a INT, A INT)", "ERR:defined twice");
    t("CREATE TABLE d1 (a INT PRIMARY KEY, b INT PRIMARY KEY)", "ERR:only one PRIMARY KEY");
    t("CREATE TABLE d1 (a STRNG)", "ERR:Unknown type");
    t("CREATE TABLE U (z INT)", "ERR:already exists");
    t("ALTER TABLE u RENAME TO customers", "ERR:already exists");
    t("ALTER TABLE u RENAME TO u2", "OK:0");
    t("SELECT COUNT(*) FROM u2", "4");
    t("SELECT * FROM u", "ERR:not found");

    // ── tipi numerici ──
    t("CREATE TABLE nums (id INT PRIMARY KEY, v BIGINT, d DECIMAL)", "OK:0");
    t("INSERT INTO nums VALUES (1, 5000000000, 10.5), (2, -3000000000, 9), (3, 7, 100)", "OK:3");
    t("SELECT id FROM nums ORDER BY v", "2;3;1");
    t("SELECT id FROM nums ORDER BY d", "2;1;3");
    t("SELECT MAX(d), MIN(d), SUM(v) FROM nums", "100|9|2000000007");
    t("SELECT id FROM nums WHERE d > 9.5 ORDER BY id", "1;3");

    // ── SELECT senza FROM ──
    t("SELECT 1", "1");
    t("SELECT 1 + 2 AS three, UPPER('x'), ROUND(2.5, 400), ROUND(123, -2)", "3|X|2.500000000000000000000000000000|100");
    t("SELECT LENGTH(NOW()) WHERE 1 = 0", "");
    t("SELECT *", "ERR:needs a FROM");
    t("SELECT id", "ERR:Unknown column 'id'");

    // ── espressioni enormi: niente crash, limiti chiari ──
    {
        static char big[200000];
        size_t k = (size_t)sprintf(big, "SELECT id FROM n WHERE id = ");
        for (int i = 0; i < 3000; i++) big[k++] = '(';
        big[k++] = '1';
        for (int i = 0; i < 3000; i++) big[k++] = ')';
        big[k] = '\0';
        t(big, "ERR:too complex");
        k = (size_t)sprintf(big, "SELECT COUNT(*) FROM n WHERE id IN (");
        for (int i = 1; i <= 2000; i++) k += (size_t)sprintf(big + k, "%s%d", i > 1 ? ", " : "", i);
        sprintf(big + k, ")");
        t(big, "3");
        k = (size_t)sprintf(big, "SELECT COUNT(*) FROM n WHERE id = -1");
        for (int i = 1; i <= 1000; i++) k += (size_t)sprintf(big + k, " OR id = %d", i);
        t(big, "3");
        k = (size_t)sprintf(big, "SELECT COUNT(*) FROM n WHERE id > 0");
        for (int i = 1; i <= 1000; i++) k += (size_t)sprintf(big + k, " AND id < %d", 5000 + i);
        t(big, "3");
    }

    // ── prestazioni: chiave primaria indicizzata ──
    t("CREATE TABLE perf (id INT PRIMARY KEY, v VARCHAR(20))", "OK:0");
    double t0 = now_ms();
    char sql[128];
    for (int i = 1; i <= 20000; i++) {
        snprintf(sql, sizeof(sql), "INSERT INTO perf VALUES (%d, 'value %d')", i, i);
        QueryResult* r = db_execute(sql);
        if (!r || !r->success) { failed++; printf("FAIL perf insert %d: %s\n", i, r ? r->error : "null"); db_result_free(r); break; }
        db_result_free(r);
    }
    double t1 = now_ms();
    for (int i = 1; i <= 2000; i++) {
        snprintf(sql, sizeof(sql), "SELECT v FROM perf WHERE id = %d", (i * 7919) % 20000 + 1);
        QueryResult* r = db_execute(sql);
        if (!r || !r->success || r->num_rows != 1) { failed++; printf("FAIL perf lookup %d\n", i); db_result_free(r); break; }
        db_result_free(r);
    }
    double t2 = now_ms();
    tests++;
    printf("perf: 20000 INSERT in %.0f ms, 2000 lookups by key in %.0f ms\n", t1 - t0, t2 - t1);
    if (t1 - t0 > 20000 || t2 - t1 > 5000) { failed++; printf("FAIL: too slow\n"); }
    t("SELECT COUNT(*) FROM perf", "20000");
    t("SELECT id FROM perf ORDER BY id DESC LIMIT 3 OFFSET 2", "19998;19997;19996");           // top-k con heap
    t("SELECT id % 7, id FROM perf ORDER BY id % 7 DESC, id LIMIT 4", "6|6;6|13;6|20;6|27");  // pareggi: ordine stabile
    t("SELECT MAX(id), COUNT(DISTINCT id % 10) FROM perf GROUP BY id % 2 ORDER BY 1", "19999|5;20000|5");
    t("INSERT INTO perf VALUES (777, 'dup')", "ERR:Duplicate entry '777'");

    // ── Basi di Dati 1: subquery, operatori insiemistici, CASE, WITH (schema universitario) ──
    t("CREATE DATABASE uni", "OK:0");
    t("USE uni", "OK:0");
    t("CREATE TABLE studente (matricola INT PRIMARY KEY, nome VARCHAR(20), citta VARCHAR(20))", "OK:0");
    t("CREATE TABLE corso (codice VARCHAR(5) PRIMARY KEY, titolo VARCHAR(30), cfu INT)", "OK:0");
    t("CREATE TABLE esame (matricola INT, corso VARCHAR(5), voto INT)", "OK:0");
    t("INSERT INTO studente VALUES (1, 'Anna', 'Milano'), (2, 'Bruno', 'Roma'), (3, 'Carla', 'Milano'), (4, 'Dario', 'Torino'), (5, 'Elena', NULL)", "OK:5");
    t("INSERT INTO corso VALUES ('BD1', 'Basi di dati 1', 9), ('BD2', 'Basi di dati 2', 6), ('AN1', 'Analisi 1', 12)", "OK:3");
    t("INSERT INTO esame VALUES (1, 'BD1', 30), (1, 'BD2', 28), (1, 'AN1', 25), (2, 'BD1', 18), (2, 'AN1', 30), "
      "(3, 'BD1', 27), (3, 'BD2', 30), (3, 'AN1', 24), (4, 'BD2', 22)", "OK:9");
    // IN / NOT IN
    t("SELECT nome FROM studente WHERE matricola IN (SELECT matricola FROM esame WHERE voto = 30) ORDER BY nome", "Anna;Bruno;Carla");
    t("SELECT nome FROM studente WHERE matricola NOT IN (SELECT matricola FROM esame)", "Elena");
    t("SELECT nome FROM studente WHERE citta NOT IN (SELECT citta FROM studente WHERE matricola > 3)", "");   // la subquery contiene NULL
    t("SELECT nome FROM studente WHERE citta IN (SELECT citta FROM studente WHERE matricola > 3)", "Dario");
    t("SELECT nome FROM studente WHERE matricola IN (SELECT matricola FROM esame WHERE corso IN "
      "(SELECT codice FROM corso WHERE cfu = 6)) ORDER BY nome", "Anna;Carla;Dario");
    // EXISTS / NOT EXISTS correlate
    t("SELECT nome FROM studente s WHERE EXISTS (SELECT * FROM esame e WHERE e.matricola = s.matricola AND e.voto >= 28) ORDER BY nome",
      "Anna;Bruno;Carla");
    t("SELECT nome FROM studente s WHERE NOT EXISTS (SELECT * FROM esame e WHERE e.matricola = s.matricola)", "Elena");
    // divisione relazionale: studenti che hanno superato TUTTI i corsi
    t("SELECT nome FROM studente s WHERE NOT EXISTS (SELECT * FROM corso c WHERE NOT EXISTS "
      "(SELECT * FROM esame e WHERE e.matricola = s.matricola AND e.corso = c.codice)) ORDER BY nome", "Anna;Carla");
    t("SELECT s.nome FROM studente s JOIN esame e ON e.matricola = s.matricola GROUP BY s.nome "
      "HAVING COUNT(*) = (SELECT COUNT(*) FROM corso) ORDER BY s.nome", "Anna;Carla");
    // subquery scalari
    t("SELECT DISTINCT s.nome FROM studente s JOIN esame e ON e.matricola = s.matricola WHERE e.voto = (SELECT MAX(voto) FROM esame) ORDER BY s.nome",
      "Anna;Bruno;Carla");
    t("SELECT nome, (SELECT COUNT(*) FROM esame e WHERE e.matricola = s.matricola) FROM studente s ORDER BY matricola",
      "Anna|3;Bruno|2;Carla|3;Dario|1;Elena|0");
    t("SELECT nome, (SELECT AVG(voto) FROM esame e WHERE e.matricola = s.matricola) AS media FROM studente s WHERE matricola = 2", "Bruno|24.0000");
    t("SELECT matricola FROM esame GROUP BY matricola HAVING AVG(voto) > (SELECT AVG(voto) FROM esame) ORDER BY matricola", "1;3");
    t("SELECT (SELECT voto FROM esame)", "ERR:more than one row");
    t("SELECT (SELECT voto FROM esame WHERE voto > 100)", "NULL");
    t("SELECT nome FROM studente WHERE matricola IN (SELECT matricola, voto FROM esame)", "ERR:exactly one column");
    t("SELECT nome FROM studente WHERE matricola IN (SELECT pippo FROM esame)", "ERR:Unknown column 'pippo'");
    // ANY / ALL
    t("SELECT matricola, voto FROM esame WHERE voto >= ALL (SELECT voto FROM esame) ORDER BY matricola", "1|30;2|30;3|30");
    t("SELECT DISTINCT matricola FROM esame WHERE voto < ANY (SELECT voto FROM esame WHERE matricola = 4)", "2");
    t("SELECT COUNT(*) FROM esame WHERE voto > ALL (SELECT voto FROM esame WHERE matricola = 99)", "9");   // ALL su insieme vuoto: vero
    // tabelle derivate e WITH
    t("SELECT AVG(n) FROM (SELECT matricola, COUNT(*) AS n FROM esame GROUP BY matricola) AS t", "2.2500");   // AVG di interi: DECIMAL scala 4 (MySQL)
    t("SELECT MAX(n) FROM (SELECT COUNT(*) AS n FROM esame GROUP BY corso)", "3");
    t("WITH medie AS (SELECT matricola, AVG(voto) AS media FROM esame GROUP BY matricola) "
      "SELECT s.nome FROM studente s JOIN medie m ON m.matricola = s.matricola WHERE m.media >= 27 ORDER BY s.nome", "Anna;Carla");
    t("WITH a AS (SELECT matricola FROM esame WHERE voto = 30), b AS (SELECT * FROM a WHERE matricola > 1) SELECT COUNT(*) FROM b", "2");
    // UNION / INTERSECT / EXCEPT
    t("SELECT citta FROM studente WHERE citta IS NOT NULL UNION SELECT 'Roma' ORDER BY citta", "Milano;Roma;Torino");
    t("SELECT COUNT(*) FROM (SELECT matricola FROM esame UNION ALL SELECT matricola FROM studente) AS u", "14");
    t("SELECT matricola FROM esame WHERE corso = 'BD1' INTERSECT SELECT matricola FROM esame WHERE corso = 'BD2' ORDER BY 1", "1;3");
    t("SELECT matricola FROM studente EXCEPT SELECT matricola FROM esame", "5");
    t("SELECT 1 UNION SELECT 2 INTERSECT SELECT 3", "1");                 // INTERSECT lega più di UNION
    t("SELECT 2 UNION SELECT 1 UNION SELECT 2 ORDER BY 1 DESC LIMIT 1", "2");
    t("SELECT 1 UNION SELECT 1, 2", "ERR:same number of columns");
    // P4.27: query tra parentesi, con ORDER BY / LIMIT propri di ogni ramo
    t("(SELECT 1)", "1");
    t("((SELECT 2) ORDER BY 1)", "2");
    t("(SELECT matricola FROM esame ORDER BY voto DESC, matricola LIMIT 1) UNION ALL (SELECT matricola FROM esame ORDER BY voto, matricola LIMIT 1) "
      "ORDER BY 1 DESC", "2;1");
    t("SELECT 3 UNION (SELECT 4) ORDER BY 1 DESC LIMIT 1", "4");
    t("(SELECT 1 UNION SELECT 2) INTERSECT (SELECT 2)", "2");
    t("SELECT COUNT(*) FROM ((SELECT matricola FROM esame LIMIT 2) UNION ALL (SELECT matricola FROM studente LIMIT 3)) AS u", "5");
    t("WITH w(n) AS ((SELECT 7) UNION (SELECT 8)) SELECT SUM(n) FROM w", "15");
    t("(SELECT 1", "ERR:Expected ')'");
    t("(WITH w AS (SELECT 1) SELECT * FROM w", "ERR:Expected ')'");       // fuzz: i WITH interni non vanno persi
    t("(WITH w AS (SELECT 1) SELECT * FROM w UNION SELECT 1 x", "ERR:");
    t("CREATE TABLE p427 AS (SELECT 1 AS x) UNION ALL (SELECT 2)", "OK:2");
    t("INSERT INTO p427 (SELECT 3) UNION (SELECT 4)", "OK:2");
    t("INSERT INTO p427 (x) (SELECT 5)", "OK:1");
    t("SELECT SUM(x) FROM p427", "15");
    t("DROP TABLE p427", "OK:0");
    t("SELECT nome FROM studente UNION SELECT titolo FROM corso ORDER BY voto", "ERR:must name a result column");
    // funzioni finestra
    t("SELECT corso, matricola, ROW_NUMBER() OVER (PARTITION BY corso ORDER BY voto DESC) AS pos FROM esame ORDER BY corso, pos",
      "AN1|2|1;AN1|1|2;AN1|3|3;BD1|1|1;BD1|3|2;BD1|2|3;BD2|3|1;BD2|1|2;BD2|4|3");
    t("SELECT voto, RANK() OVER (ORDER BY voto DESC), DENSE_RANK() OVER (ORDER BY voto DESC) FROM esame ORDER BY voto DESC, matricola",
      "30|1|1;30|1|1;30|1|1;28|4|2;27|5|3;25|6|4;24|7|5;22|8|6;18|9|7");
    t("SELECT matricola, corso, SUM(voto) OVER (PARTITION BY matricola ORDER BY corso) FROM esame WHERE matricola = 1 ORDER BY corso",
      "1|AN1|25;1|BD1|55;1|BD2|83");
    t("SELECT matricola, voto, AVG(voto) OVER (PARTITION BY matricola) FROM esame WHERE matricola = 2 ORDER BY voto", "2|18|24.0000;2|30|24.0000");
    t("SELECT COUNT(*) OVER () FROM esame LIMIT 1", "9");
    t("SELECT corso, voto, LAG(voto) OVER (PARTITION BY corso ORDER BY voto), LEAD(voto, 1, 0) OVER (PARTITION BY corso ORDER BY voto) "
      "FROM esame WHERE corso = 'BD1' ORDER BY voto", "BD1|18|NULL|27;BD1|27|18|30;BD1|30|27|0");
    t("SELECT corso, RANK() OVER (ORDER BY AVG(voto) DESC) FROM esame GROUP BY corso ORDER BY 2", "BD2|1;AN1|2;BD1|3");
    t("SELECT corso, matricola FROM (SELECT corso, matricola, ROW_NUMBER() OVER (PARTITION BY corso ORDER BY voto DESC) AS r FROM esame) AS t "
      "WHERE r = 1 ORDER BY corso", "AN1|2;BD1|1;BD2|3");
    t("SELECT voto, NTILE(2) OVER (ORDER BY voto) FROM esame WHERE corso = 'BD1' ORDER BY voto", "18|1;27|1;30|2");
    t("SELECT DISTINCT corso, FIRST_VALUE(matricola) OVER (PARTITION BY corso ORDER BY voto DESC) FROM esame ORDER BY corso", "AN1|2;BD1|1;BD2|3");
    t("SELECT matricola, MAX(voto) OVER (PARTITION BY matricola) - voto AS distacco FROM esame WHERE corso = 'AN1' ORDER BY matricola", "1|0;2|0;3|0");
    t("SELECT voto FROM esame WHERE ROW_NUMBER() OVER () = 1", "ERR:not allowed in WHERE");
    t("SELECT ROW_NUMBER() FROM esame", "ERR:Unknown function");
    t("SELECT UPPER(corso) OVER () FROM esame", "ERR:cannot be used with OVER");
    // frame delle funzioni finestra
    t("SELECT voto, SUM(voto) OVER (ORDER BY voto ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM esame WHERE corso = 'BD1' ORDER BY voto",
      "18|45;27|75;30|57");
    t("SELECT voto, MAX(voto) OVER (ORDER BY voto ROWS BETWEEN CURRENT ROW AND 1 FOLLOWING) FROM esame WHERE corso = 'BD1' ORDER BY voto",
      "18|27;27|30;30|30");
    t("SELECT voto, MIN(voto) OVER (ORDER BY voto DESC ROWS 1 PRECEDING) FROM esame WHERE corso = 'BD1' ORDER BY voto DESC",
      "30|30;27|27;18|18");
    t("SELECT voto, COUNT(*) OVER (ORDER BY voto ROWS 1 PRECEDING) FROM esame WHERE corso = 'BD1' ORDER BY voto", "18|1;27|2;30|2");
    t("SELECT voto, SUM(voto) OVER (ORDER BY voto ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING) FROM esame WHERE corso = 'BD1' ORDER BY voto",
      "18|NULL;27|18;30|45");
    t("SELECT voto, LAST_VALUE(voto) OVER (ORDER BY voto ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) FROM esame WHERE corso = 'BD1' ORDER BY voto",
      "18|30;27|30;30|30");
    t("SELECT DISTINCT voto, COUNT(*) OVER (ORDER BY voto DESC RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING) FROM esame ORDER BY voto DESC",
      "30|9;28|6;27|5;25|4;24|3;22|2;18|1");
    t("SELECT DISTINCT voto, COUNT(*) OVER (ORDER BY voto DESC RANGE UNBOUNDED PRECEDING) FROM esame ORDER BY voto DESC LIMIT 2", "30|3;28|4");
    t("SELECT corso, voto, ROUND(AVG(voto) OVER (PARTITION BY corso ORDER BY voto ROWS BETWEEN 1 PRECEDING AND CURRENT ROW), 1) FROM esame "
      "WHERE corso <> 'BD2' ORDER BY corso, voto", "AN1|24|24;AN1|25|24.5;AN1|30|27.5;BD1|18|18;BD1|27|22.5;BD1|30|28.5");
    t("SELECT voto, SUM(voto) OVER (ORDER BY voto RANGE 1 PRECEDING) FROM esame ORDER BY voto", "18|18;22|22;24|24;25|49;27|27;28|55;30|90;30|90;30|90");
    t("SELECT voto, COUNT(*) OVER (ORDER BY voto DESC RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING) FROM esame ORDER BY voto LIMIT 3", "18|1;22|2;24|3");
    t("SELECT SUM(voto) OVER (ORDER BY voto, corso RANGE 1 PRECEDING) FROM esame", "ERR:exactly one ORDER BY");
    t("SELECT SUM(voto) OVER (ORDER BY voto ROWS BETWEEN CURRENT ROW AND 1 PRECEDING) FROM esame", "ERR:must start before it ends");
    t("SELECT SUM(voto) OVER (ROWS BETWEEN 1 PRECEDING) FROM esame", "ERR:Expected AND");
    // CASE
    t("SELECT nome, CASE WHEN citta = 'Milano' THEN 'MI' WHEN citta IS NULL THEN '?' ELSE 'altro' END FROM studente ORDER BY matricola",
      "Anna|MI;Bruno|altro;Carla|MI;Dario|altro;Elena|?");
    t("SELECT CASE cfu WHEN 9 THEN 'nove' WHEN 6 THEN 'sei' END FROM corso ORDER BY codice", "NULL;nove;sei");
    t("SELECT SUM(CASE WHEN voto >= 28 THEN 1 ELSE 0 END) FROM esame", "4");
    t("SELECT CASE WHEN 1 THEN 'x' END", "x");
    t("SELECT CASE WHEN 1 'x' END", "ERR:Expected THEN");
    // join impliciti (FROM a, b WHERE ...) e outer join
    t("SELECT s.nome, c.titolo FROM studente s, esame e, corso c WHERE s.matricola = e.matricola AND e.corso = c.codice AND e.voto = 18",
      "Bruno|Basi di dati 1");
    {
        tests++;
        QueryResult* r = db_execute("EXPLAIN SELECT s.nome FROM studente s, esame e WHERE s.matricola = e.matricola AND e.voto = 18");
        char got[4096];
        if (r && r->success) render(r, got, sizeof(got)); else snprintf(got, sizeof(got), "ERR");
        if (!strstr(got, "Hash join") || !strstr(got, "WHERE e.voto = 18 (on e, before the joins)")) {
            failed++;
            printf("FAIL %d: implicit join plan\n   got: %s\n", tests, got);
        }
        db_result_free(r);
    }
    {
        tests++;
        QueryResult* r = db_execute("EXPLAIN ANALYZE SELECT nome FROM studente s WHERE NOT EXISTS "
                                    "(SELECT * FROM esame e WHERE e.matricola = s.matricola)");
        char got[4096];
        if (r && r->success) render(r, got, sizeof(got)); else snprintf(got, sizeof(got), "ERR");
        if (!r || !r->success || r->num_cols != 5 || !strstr(got, "Table scan|s (about 5 rows)|5|5") ||
            !strstr(got, "executed 5 times") || !strstr(got, "lookup by matricola in a hash table built once") ||
            !strstr(got, "Result|1 rows in") || strstr(got, "rows in 0.000 ms")) {
            failed++;
            printf("FAIL %d: EXPLAIN ANALYZE\n   got: %s\n", tests, got);
        }
        db_result_free(r);
    }
    // scansioni per intervallo con l'indice ordinato
    t("CREATE TABLE cifre (d INT)", "OK:0");
    t("INSERT INTO cifre VALUES (0), (1), (2), (3), (4), (5), (6), (7), (8), (9)", "OK:10");
    t("CREATE TABLE rg (id INT PRIMARY KEY, cod VARCHAR(10), v INT)", "OK:0");
    t("INSERT INTO rg SELECT a.d * 100 + b.d * 10 + c.d, CONCAT('k', a.d, b.d, c.d), MOD(a.d * 100 + b.d * 10 + c.d, 7) "
      "FROM cifre a, cifre b, cifre c", "OK:1000");
    t("CREATE INDEX rg_cod ON rg (cod)", "OK:0");
    t("SELECT COUNT(*), MIN(id), MAX(id) FROM rg WHERE id BETWEEN 100 AND 149", "50|100|149");
    t("SELECT id FROM rg WHERE id > 995", "996;997;998;999");
    t("SELECT id FROM rg WHERE 3 >= id", "0;1;2;3");
    t("SELECT id FROM rg WHERE id >= 10 AND id < 13 AND v <> 4", "10;12");
    t("SELECT id FROM rg WHERE id > 997.5", "998;999");
    t("SELECT cod FROM rg WHERE cod >= 'k997'", "k997;k998;k999");
    t("SELECT cod FROM rg WHERE cod < 'k002'", "k000;k001");
    t("SELECT COUNT(*) FROM rg WHERE id < NULL", "0");
    t("SELECT COUNT(*) FROM rg WHERE id > 'abc'", "0");
    t("SELECT COUNT(*) FROM rg WHERE id > 100", "899");
    t("DELETE FROM rg WHERE id BETWEEN 990 AND 994", "OK:5");
    t("INSERT INTO rg VALUES (5000, 'z', 0), (-7, 'a', 0)", "OK:2");
    t("SELECT id FROM rg WHERE id > 988 AND id < 996 OR id > 4000", "989;995;5000");
    t("SELECT id FROM rg WHERE id > 988 AND id < 996", "989;995");
    t("SELECT id FROM rg WHERE id < 1 ORDER BY id", "-7;0");
    {
        tests++;
        QueryResult* r = db_execute("EXPLAIN ANALYZE SELECT * FROM rg WHERE id BETWEEN 200 AND 219");
        QueryResult* r2 = db_execute("EXPLAIN SELECT * FROM rg WHERE id > 10");
        char got[4096], got2[4096];
        if (r && r->success) render(r, got, sizeof(got)); else snprintf(got, sizeof(got), "ERR");
        if (r2 && r2->success) render(r2, got2, sizeof(got2)); else snprintf(got2, sizeof(got2), "ERR");
        if (!strstr(got, "Index range scan|rg using rg.id (ordered in-memory index: 20 rows in the range") ||
            !strstr(got, "|20|20") || !strstr(got2, "Table scan") || !strstr(got2, "too many")) {
            failed++;
            printf("FAIL %d: index range scan plan\n   got: %s\n   got: %s\n", tests, got, got2);
        }
        db_result_free(r);
        db_result_free(r2);
    }
    t("SELECT s.nome FROM studente s LEFT JOIN esame e ON e.matricola = s.matricola WHERE e.matricola IS NULL", "Elena");
    t("SELECT s.nome, COUNT(e.voto) FROM studente s LEFT JOIN esame e ON e.matricola = s.matricola AND e.voto = 30 "
      "GROUP BY s.nome ORDER BY s.nome", "Anna|1;Bruno|1;Carla|1;Dario|0;Elena|0");
    t("SELECT c.codice, s.nome FROM esame e RIGHT JOIN corso c ON c.codice = e.corso AND e.voto = 18 LEFT JOIN studente s ON s.matricola = e.matricola ORDER BY c.codice",
      "AN1|NULL;BD1|Bruno;BD2|NULL");
    // FULL OUTER JOIN, NATURAL JOIN, USING
    t("CREATE TABLE iscritto (matricola INT, corso VARCHAR(5))", "OK:0");
    t("INSERT INTO iscritto VALUES (1, 'BD1'), (5, 'BD1'), (9, 'XX')", "OK:3");
    t("SELECT s.nome, i.corso FROM studente s FULL OUTER JOIN iscritto i ON i.matricola = s.matricola ORDER BY s.matricola, i.corso",
      "NULL|XX;Anna|BD1;Bruno|NULL;Carla|NULL;Dario|NULL;Elena|BD1");
    t("SELECT COUNT(*) FROM studente s FULL JOIN iscritto i ON i.matricola = s.matricola WHERE s.matricola IS NULL OR i.corso IS NULL", "4");
    t("SELECT * FROM studente NATURAL JOIN iscritto ORDER BY matricola", "1|Anna|Milano|BD1;5|Elena|NULL|BD1");
    t("SELECT nome, corso FROM studente JOIN iscritto USING (matricola) ORDER BY matricola", "Anna|BD1;Elena|BD1");
    t("SELECT matricola, nome FROM studente LEFT JOIN iscritto USING (matricola) WHERE corso IS NULL ORDER BY matricola", "2|Bruno;3|Carla;4|Dario");
    t("SELECT * FROM studente s FULL JOIN iscritto i USING (matricola) ORDER BY matricola", "1|Anna|Milano|BD1;2|Bruno|Roma|NULL;3|Carla|Milano|NULL;"
      "4|Dario|Torino|NULL;5|Elena|NULL|BD1;9|NULL|NULL|XX");
    t("SELECT * FROM studente JOIN iscritto USING (pippo)", "ERR:USING");
    cols("SELECT matricola, corso FROM studente FULL JOIN iscritto USING (matricola) WHERE matricola = 9", "matricola|iscritto.corso", "INT|VARCHAR");
    cols("SELECT * FROM studente NATURAL JOIN iscritto", "matricola|studente.nome|studente.citta|iscritto.corso", "INT|VARCHAR|VARCHAR|VARCHAR");
    // WITH RECURSIVE e nomi delle colonne di WITH
    t("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n WHERE x < 5) SELECT SUM(x), COUNT(*) FROM n", "15|5");
    t("WITH RECURSIVE f(n, v) AS (SELECT 1, 1 UNION ALL SELECT n + 1, v * (n + 1) FROM f WHERE n < 20) SELECT v FROM f WHERE n = 20",
      "2432902008176640000");
    t("CREATE TABLE persona (id INT PRIMARY KEY, nome VARCHAR(10), capo INT REFERENCES persona)", "OK:0");
    t("INSERT INTO persona VALUES (1, 'Ada', NULL), (2, 'Bea', 1), (3, 'Ciro', 2), (4, 'Dino', 2), (5, 'Eva', 4)", "OK:5");
    t("WITH RECURSIVE sotto(id, livello) AS (SELECT id, 0 FROM persona WHERE id = 2 "
      "UNION ALL SELECT p.id, s.livello + 1 FROM persona p JOIN sotto s ON p.capo = s.id) SELECT id, livello FROM sotto ORDER BY id",
      "2|0;3|1;4|1;5|2");
    t("WITH RECURSIVE capi AS (SELECT capo FROM persona WHERE id = 5 UNION SELECT p.capo FROM persona p, capi c WHERE p.id = c.capo) "
      "SELECT COUNT(capo) FROM capi", "3");
    t("CREATE TABLE arco (da INT, a INT)", "OK:0");
    t("INSERT INTO arco VALUES (1, 2), (2, 3), (3, 1), (3, 4)", "OK:4");
    t("WITH RECURSIVE r(n) AS (SELECT 1 UNION SELECT a FROM arco JOIN r ON da = n) SELECT n FROM r ORDER BY n", "1;2;3;4");   // ciclo: UNION si ferma
    t("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT a FROM arco JOIN r ON da = n) SELECT COUNT(*) FROM r", "ERR:does not stop");
    t("WITH RECURSIVE r(n) AS (SELECT n FROM r UNION SELECT 1) SELECT * FROM r", "ERR:anchor");
    t("WITH t(a, b) AS (SELECT 1, 2) SELECT b FROM t", "2");
    t("WITH t(a) AS (SELECT 1, 2) SELECT * FROM t", "ERR:names 1 column");
    // ALTER TABLE ... ADD / DROP / RENAME COLUMN
    t("ALTER TABLE studente ADD COLUMN email VARCHAR(40)", "OK:0");
    t("SELECT matricola, email FROM studente WHERE matricola = 1", "1|NULL");
    t("ALTER TABLE studente ADD anno INT NOT NULL", "ERR:give it a DEFAULT");
    t("ALTER TABLE studente ADD anno INT NOT NULL DEFAULT 2024 CHECK (anno >= 2000)", "OK:0");
    t("SELECT COUNT(*) FROM studente WHERE anno = 2024", "5");
    t("INSERT INTO studente VALUES (9, 'Zeno', 'Pisa', 'z@x.it', 1990)", "ERR:CHECK constraint");
    t("INSERT INTO studente (matricola, nome) VALUES (9, 'Zeno')", "OK:1");
    t("SELECT anno, email FROM studente WHERE matricola = 9", "2024|NULL");
    t("ALTER TABLE studente ADD nome INT", "ERR:already exists");
    t("ALTER TABLE studente DROP COLUMN anno", "ERR:used by constraint");
    t("ALTER TABLE studente DROP COLUMN matricola", "ERR:used by constraint");
    t("ALTER TABLE studente RENAME COLUMN anno TO anno_iscrizione", "OK:0");
    t("SHOW CONSTRAINTS FROM studente", "#2");
    t("INSERT INTO studente (matricola, nome, anno_iscrizione) VALUES (10, 'Ugo', 1500)", "ERR:anno_iscrizione >= 2000");
    t("ALTER TABLE studente DROP COLUMN email", "OK:0");
    t("SELECT * FROM studente WHERE matricola = 1", "1|Anna|Milano|2024");
    // DDL dentro una transazione: commit implicito prima, come MySQL (la modifica alla tabella resta dopo ROLLBACK)
    t("BEGIN", "OK:0");
    t("ALTER TABLE studente ADD x INT", "OK:0");
    t("ROLLBACK", "OK:0");
    t("ALTER TABLE studente DROP COLUMN x", "OK:0");
    t("ALTER TABLE corso RENAME COLUMN codice TO sigla", "OK:0");
    t("SELECT COUNT(*) FROM esame e JOIN corso c ON c.sigla = e.corso", "9");
    t("DELETE FROM studente WHERE matricola = 9", "OK:1");
    t("SHOW CONSTRAINTS FROM esame", "#0");
    // ALTER TABLE ... ALTER COLUMN: tipo, DEFAULT, NOT NULL
    t("CREATE TABLE misura (id INT PRIMARY KEY, valore VARCHAR(10), nota VARCHAR(20), quando VARCHAR(20))", "OK:0");
    t("INSERT INTO misura VALUES (1, '12', 'breve', '2025-03-01'), (2, '7.0', 'una nota lunga', NULL), (3, NULL, NULL, '2025-04-02')", "OK:3");
    t("ALTER TABLE misura ALTER COLUMN valore TYPE INT", "OK:0");
    t("SELECT id, valore + 1 FROM misura ORDER BY valore", "3|NULL;2|8;1|13");
    t("ALTER TABLE misura ALTER COLUMN nota SET DATA TYPE VARCHAR(10)", "ERR:Value too long for column 'nota' (14 characters, maximum 10)");
    t("SELECT nota FROM misura WHERE id = 2", "una nota lunga");
    t("ALTER TABLE misura MODIFY nota VARCHAR(5)", "ERR:Cannot change the type of 'nota'");
    t("ALTER TABLE misura MODIFY COLUMN quando DATE", "OK:0");
    t("INSERT INTO misura VALUES (4, 1, 'x', '2025-02-30')", "ERR:valid date");
    t("ALTER TABLE misura ALTER valore TYPE FLOAT", "OK:0");
    t("INSERT INTO misura (id, valore) VALUES (4, 2.5)", "OK:1");
    t("ALTER TABLE misura ALTER COLUMN valore TYPE INT", "ERR:expects an integer, got '2.5'");
    t("ALTER TABLE misura ALTER COLUMN valore TYPE COLORE", "ERR:Unknown type");
    t("ALTER TABLE misura ALTER COLUMN nota SET DEFAULT 'nessuna'", "OK:0");
    t("INSERT INTO misura (id) VALUES (5)", "OK:1");
    t("SELECT nota FROM misura WHERE id = 5", "nessuna");
    t("ALTER TABLE misura ALTER COLUMN nota DROP DEFAULT", "OK:0");
    t("ALTER TABLE misura ALTER COLUMN valore SET DEFAULT 'tanto'", "ERR:expects a number");
    t("ALTER TABLE misura ALTER COLUMN nota SET NOT NULL", "ERR:contains NULL in 2 rows");
    t("UPDATE misura SET nota = '-' WHERE nota IS NULL", "OK:2");
    t("ALTER TABLE misura ALTER COLUMN nota SET NOT NULL", "OK:0");
    t("INSERT INTO misura (id) VALUES (6)", "ERR:cannot be NULL");
    t("ALTER TABLE misura ALTER COLUMN nota DROP NOT NULL", "OK:0");
    t("INSERT INTO misura (id) VALUES (6)", "OK:1");
    t("ALTER TABLE misura ALTER COLUMN id DROP NOT NULL", "ERR:primary key");
    t("ALTER TABLE misura ALTER COLUMN id TYPE BIGINT", "OK:0");
    t("SELECT id FROM misura WHERE id = 4", "4");
    t("ALTER TABLE misura ALTER COLUMN nota", "ERR:Expected TYPE, SET or DROP");
    t("DROP TABLE misura", "OK:0");
    // INSERT ... SELECT, UPDATE e DELETE con subquery
    t("CREATE TABLE lodati (matricola INT, voto INT)", "OK:0");
    t("INSERT INTO lodati SELECT matricola, voto FROM esame WHERE voto = 30", "OK:3");
    t("INSERT INTO lodati (matricola) SELECT matricola FROM studente WHERE citta = 'Torino'", "OK:1");
    t("SELECT COUNT(*), COUNT(voto) FROM lodati", "4|3");
    t("INSERT INTO lodati SELECT matricola FROM esame", "ERR:Column count doesn't match");
    t("DELETE FROM lodati WHERE matricola IN (SELECT matricola FROM studente WHERE citta = 'Roma')", "OK:1");
    t("UPDATE studente SET citta = 'Napoli' WHERE matricola NOT IN (SELECT matricola FROM esame)", "OK:1");
    t("SELECT citta FROM studente WHERE matricola = 5", "Napoli");
    // correlata nella DELETE: esami sotto la media del proprio corso
    t("DELETE FROM esame WHERE voto < (SELECT AVG(voto) FROM esame e2 WHERE e2.corso = esame.corso)", "OK:4");
    t("SELECT COUNT(*) FROM esame", "5");

    // ── vincoli di integrità: PRIMARY KEY composta, UNIQUE, CHECK, FOREIGN KEY con azioni ──
    t("CREATE DATABASE vinc", "OK:0");
    t("USE vinc", "OK:0");
    t("CREATE TABLE dipartimento (codice CHAR(3) PRIMARY KEY, nome VARCHAR(30) NOT NULL UNIQUE)", "OK:0");
    t("CREATE TABLE impiegato (matricola INT PRIMARY KEY, nome VARCHAR(30) NOT NULL, stipendio INT CHECK (stipendio > 0), "
      "dip CHAR(3) REFERENCES dipartimento ON DELETE SET NULL ON UPDATE CASCADE, capo INT, "
      "CONSTRAINT fk_capo FOREIGN KEY (capo) REFERENCES impiegato (matricola) ON DELETE CASCADE, "
      "CONSTRAINT stip_max CHECK (stipendio <= 10000))", "OK:0");
    t("ALTER TABLE impiegato ALTER COLUMN dip TYPE VARCHAR(5)", "ERR:part of foreign key");
    t("ALTER TABLE dipartimento ALTER COLUMN codice TYPE VARCHAR(5)", "ERR:referenced by foreign key");
    t("INSERT INTO dipartimento VALUES ('AMM', 'Amministrazione'), ('PRO', 'Produzione')", "OK:2");
    t("INSERT INTO dipartimento VALUES ('XXX', 'Produzione')", "ERR:Duplicate entry 'Produzione' for unique key 'nome'");
    t("INSERT INTO impiegato VALUES (1, 'Rossi', 5000, 'AMM', NULL)", "OK:1");
    t("INSERT INTO impiegato VALUES (2, 'Bianchi', 3000, 'PRO', 1), (3, 'Verdi', 2000, 'PRO', 2)", "OK:2");   // 3 riferisce 2 dello stesso INSERT
    t("INSERT INTO impiegato VALUES (4, 'Neri', 1000, 'ZZZ', NULL)", "ERR:Foreign key");
    t("INSERT INTO impiegato VALUES (4, 'Neri', 1000, NULL, 99)", "ERR:Foreign key 'fk_capo' is violated");
    t("INSERT INTO impiegato VALUES (4, 'Neri', -5, NULL, NULL)", "ERR:CHECK constraint");
    t("INSERT INTO impiegato VALUES (4, 'Neri', 20000, NULL, NULL)", "ERR:'stip_max' is violated");
    t("INSERT INTO impiegato VALUES (4, 'Neri', NULL, NULL, NULL)", "OK:1");                 // CHECK sconosciuto: ammesso
    t("UPDATE impiegato SET stipendio = stipendio * 3 WHERE matricola = 1", "ERR:stip_max");
    t("SELECT stipendio FROM impiegato WHERE matricola = 1", "5000");
    t("UPDATE impiegato SET capo = 77 WHERE matricola = 4", "ERR:fk_capo");
    t("UPDATE dipartimento SET codice = 'ADM' WHERE codice = 'AMM'", "OK:1");               // ON UPDATE CASCADE
    t("SELECT dip FROM impiegato WHERE matricola = 1", "ADM");
    t("DELETE FROM dipartimento WHERE codice = 'PRO'", "OK:1");                            // ON DELETE SET NULL
    t("SELECT matricola FROM impiegato WHERE dip IS NULL ORDER BY 1", "2;3;4");
    t("DELETE FROM impiegato WHERE matricola = 1", "OK:1");                                // a cascata: 2 e poi 3
    t("SELECT matricola FROM impiegato", "4");
    t("UPDATE impiegato SET capo = 4 WHERE matricola = 4", "OK:1");                        // riferisce sé stesso
    t("DELETE FROM impiegato", "OK:1");
    // chiave primaria composta e chiavi esterne verso più tabelle
    t("CREATE TABLE corso (codice VARCHAR(5) PRIMARY KEY, cfu INT NOT NULL CHECK (cfu BETWEEN 1 AND 15))", "OK:0");
    t("CREATE TABLE studente (matricola INT PRIMARY KEY, nome VARCHAR(20))", "OK:0");
    t("CREATE TABLE esame (matricola INT REFERENCES studente ON DELETE CASCADE, corso VARCHAR(5) REFERENCES corso, "
      "voto INT NOT NULL CHECK (voto BETWEEN 18 AND 30), lode BOOL DEFAULT 0, PRIMARY KEY (matricola, corso), "
      "CHECK (lode = 0 OR voto = 30))", "OK:0");
    t("INSERT INTO corso VALUES ('BD1', 9), ('BD2', 6)", "OK:2");
    t("INSERT INTO corso VALUES ('XX', 20)", "ERR:CHECK constraint");
    t("INSERT INTO studente VALUES (1, 'Anna'), (2, 'Bruno')", "OK:2");
    t("INSERT INTO esame VALUES (1, 'BD1', 30, 1)", "OK:1");
    t("INSERT INTO esame VALUES (1, 'BD1', 28, 0)", "ERR:Duplicate entry '1-BD1' for primary key (matricola, corso)");
    t("INSERT INTO esame VALUES (1, 'BD2', 28, 1)", "ERR:CHECK constraint");
    t("INSERT INTO esame VALUES (2, 'BD2', 17, 0)", "ERR:CHECK constraint");
    t("INSERT INTO esame VALUES (3, 'BD2', 25, 0)", "ERR:Foreign key");
    t("INSERT INTO esame VALUES (NULL, 'BD2', 25, 0)", "ERR:cannot be NULL");
    t("INSERT INTO esame (matricola, corso, voto) VALUES (2, 'BD2', 25), (2, 'BD1', 27)", "OK:2");
    t("SELECT lode FROM esame WHERE matricola = 2 AND corso = 'BD2'", "0");
    t("UPDATE esame SET corso = 'BD1' WHERE matricola = 2 AND corso = 'BD2'", "ERR:Duplicate entry '2-BD1'");
    t("UPDATE esame SET voto = voto + 1 WHERE matricola = 2", "OK:2");
    t("DELETE FROM corso WHERE codice = 'BD1'", "ERR:referenced by table 'esame'");        // NO ACTION
    t("UPDATE studente SET matricola = 20 WHERE matricola = 2", "ERR:referenced by table 'esame'");
    t("DELETE FROM studente WHERE matricola = 1", "OK:1");                                 // CASCADE sugli esami
    t("SELECT COUNT(*) FROM esame", "2");
    t("DROP TABLE studente", "ERR:referenced by the foreign key");
    t("TRUNCATE TABLE corso", "ERR:Cannot truncate");
    t("ALTER TABLE esame DROP CONSTRAINT nope", "ERR:not found");
    t("ALTER TABLE studente ADD CONSTRAINT nome_unico UNIQUE (nome)", "OK:0");
    t("INSERT INTO studente VALUES (5, 'Bruno')", "ERR:Duplicate entry 'Bruno' for unique key 'nome'");
    t("ALTER TABLE studente DROP CONSTRAINT nome_unico", "OK:0");
    t("INSERT INTO studente VALUES (5, 'Bruno')", "OK:1");
    t("ALTER TABLE studente ADD CONSTRAINT nome_unico UNIQUE (nome)", "ERR:duplicate values");
    t("ALTER TABLE studente ADD CHECK (matricola > 0)", "OK:0");
    t("ALTER TABLE studente ADD CHECK (matricola > 3)", "ERR:CHECK constraint");
    t("ALTER TABLE studente DROP CONSTRAINT pk_studente", "ERR:uses it");
    t("CREATE TABLE bad1 (a INT REFERENCES nonexist)", "ERR:Referenced table 'nonexist' not found");
    t("CREATE TABLE bad2 (a INT REFERENCES corso (cfu))", "ERR:must be the PRIMARY KEY or a UNIQUE key");
    t("CREATE TABLE bad3 (a INT REFERENCES corso)", "ERR:different types");
    t("CREATE TABLE bad4 (a INT CHECK (b > 0))", "ERR:Unknown column 'b'");
    t("CREATE TABLE bad5 (a INT, PRIMARY KEY (a, a))", "ERR:listed twice");
    t("CREATE TABLE bad6 (a INT NOT NULL REFERENCES studente ON DELETE SET NULL)", "ERR:SET NULL is impossible");
    t("CREATE TABLE bad7 (a INT CHECK (COUNT(*) > 0))", "ERR:Aggregate functions are not allowed");
    t("CREATE TABLE bad8 (a INT CHECK (a IN (SELECT 1)))", "ERR:Subqueries are not allowed");
    t("CREATE TABLE bad9 (a INT PRIMARY KEY, b INT, PRIMARY KEY (b))", "ERR:only one PRIMARY KEY");
    t("SELECT COUNT(*) FROM bad1", "ERR:not found");                                      // nessuna tabella a metà
    // DDL rigenerato, SHOW, statistiche, CHECKPOINT
    t("SHOW CONSTRAINTS FROM esame",
      "pk_esame|PRIMARY KEY|matricola, corso|NULL|NULL|NULL|NULL;fk_esame_1|FOREIGN KEY|matricola|studente (matricola)|CASCADE|NO ACTION|NULL;"
      "fk_esame_2|FOREIGN KEY|corso|corso (codice)|NO ACTION|NO ACTION|NULL;chk_esame_1|CHECK|NULL|NULL|NULL|NULL|voto BETWEEN 18 AND 30;"
      "chk_esame_2|CHECK|NULL|NULL|NULL|NULL|lode = 0 OR voto = 30");
    t("DESCRIBE esame", "matricola|INT|NO|PRI;corso|VARCHAR(5)|NO|PRI;voto|INT|NO|;lode|BOOL|YES|");
    t("DESCRIBE dipartimento", "codice|CHAR(3)|NO|PRI;nome|VARCHAR(30)|NO|UNI");
    // come lo scrive MySQL (P3.13: lo leggono mysqldump, la riflessione degli ORM, Adminer)
    t("SHOW CREATE TABLE studente", "studente|CREATE TABLE `studente` (\n  `matricola` int NOT NULL,\n  `nome` varchar(20),\n"
      "  PRIMARY KEY (`matricola`),\n  CONSTRAINT `chk_studente_1` CHECK (matricola > 0)\n) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin");
    // nomi riservati o con spazi, default e commenti con apici, indici: il testo si riesegue (prima no)
    t("CREATE TABLE `select` (`order` INT PRIMARY KEY, `key` VARCHAR(20) DEFAULT 'it''s' COMMENT 'l''ordine', `my col` INT, "
      "ts DATETIME DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP, KEY ix_k (`key`, `my col`)) COMMENT 'tab''ella'", "OK:0");
    t("CREATE TABLE sel2 LIKE `select`", "OK:0");
    t("SELECT COUNT(*) FROM information_schema.statistics WHERE table_name = 'sel2' AND index_name = 'ix_k'", "2");
    t("SELECT column_default, column_comment FROM information_schema.columns WHERE table_name = 'sel2' AND column_name = 'key'", "it's|l'ordine");
    t("SELECT extra FROM information_schema.columns WHERE table_name = 'sel2' AND column_name = 'ts'", "DEFAULT_GENERATED on update CURRENT_TIMESTAMP");
    t("SELECT table_comment FROM information_schema.tables WHERE table_name = 'sel2'", "tab'ella");
    t("DROP TABLE sel2", "OK:0");
    t("DROP TABLE `select`", "OK:0");
    t("SHOW INDEXES FROM esame", "#3");
    t("SHOW STATUS", "#16");
    t("CHECKPOINT", "OK:0");
    t("SHOW CREATE TABLE nope", "ERR:not found");
    {
        // lo script generato ricrea gli stessi vincoli in un altro database
        tests++;
        const char* tabs[] = { "corso", "studente", "esame" };
        char* ddl[3] = {0};
        char* fks[3] = {0};
        for (int i = 0; i < 3; i++) { ddl[i] = db_get_create_statement_nofk("vinc", tabs[i]); fks[i] = db_get_foreign_keys("vinc", tabs[i]); }
        db_result_free(db_execute("CREATE DATABASE copia"));
        db_result_free(db_execute("USE copia"));
        bool ok = true;
        for (int i = 2; i >= 0 && ok; i--) {          // in ordine inverso: senza FK non importa
            QueryResult* r = ddl[i] ? db_execute(ddl[i]) : NULL;
            ok = r && r->success;
            if (!ok) printf("FAIL %d: DDL %s: %s\n", tests, ddl[i] ? ddl[i] : "NULL", r ? r->error : "");
            db_result_free(r);
        }
        for (int i = 0; i < 3 && ok; i++) {
            if (!fks[i] || !fks[i][0]) continue;
            QueryResult** rs = NULL;
            int nr = 0;
            rs = db_execute_multi(fks[i], &nr);
            for (int k = 0; k < nr; k++) if (!rs[k] || !rs[k]->success) { ok = false; printf("FAIL %d: %s: %s\n", tests, fks[i], rs[k] ? rs[k]->error : ""); }
            db_result_free_multi(rs, nr);
        }
        for (int i = 0; i < 3; i++) { db_free_string(ddl[i]); db_free_string(fks[i]); }
        if (!ok) failed++;
    }
    t("SELECT COUNT(*) FROM (SELECT 1 FROM esame) AS x", "0");
    t("INSERT INTO esame VALUES (1, 'BD1', 30, 0)", "ERR:Foreign key");
    t("SHOW CONSTRAINTS FROM esame", "#5");
    t("USE vinc", "OK:0");

    // ── UPDATE e DELETE annullati: niente righe duplicate o perse ──
    t("CREATE DATABASE tx", "OK:0");
    t("USE tx", "OK:0");
    t("CREATE TABLE c (id INT PRIMARY KEY, v INT)", "OK:0");
    t("INSERT INTO c VALUES (1, 10), (2, 20), (3, 30)", "OK:3");
    t("BEGIN", "OK:0");
    t("UPDATE c SET v = v + 1", "OK:3");
    t("ROLLBACK", "OK:0");
    t("SELECT id, v FROM c ORDER BY id", "1|10;2|20;3|30");
    t("UPDATE c SET v = 0 WHERE id = 2", "OK:1");                      // nessun duplicato della chiave
    t("BEGIN", "OK:0");
    t("UPDATE c SET v = 100 WHERE id = 1", "OK:1");
    t("SAVEPOINT s1", "OK:0");
    t("UPDATE c SET v = 200 WHERE id = 1", "OK:1");
    t("DELETE FROM c WHERE id = 3", "OK:1");
    t("INSERT INTO c VALUES (4, 40)", "OK:1");
    t("ROLLBACK TO s1", "OK:0");
    t("SELECT id, v FROM c ORDER BY id", "1|100;2|0;3|30");               // anche la DELETE è annullata
    t("UPDATE c SET v = 300 WHERE id = 1", "OK:1");
    t("ROLLBACK TO s1", "OK:0");                                         // il savepoint resta
    t("COMMIT", "OK:0");
    t("SELECT id, v FROM c ORDER BY id", "1|100;2|0;3|30");
    // regressione: dopo 64 transazioni BEGIN falliva per sempre (i posti non venivano riusati)
    for (int i = 0; i < 100; i++) {
        t("BEGIN", "OK:0");
        t("UPDATE c SET v = v + 1 WHERE id = 2", "OK:1");
        t(i % 2 ? "COMMIT" : "ROLLBACK", "OK:0");
    }
    t("SELECT v FROM c WHERE id = 2", "50");
    // ROLLBACK letto dal buffer del log (non scritto) e di una transazione più grande del buffer (1 MiB, in parte nel file)
    t("CREATE TABLE rbig (id INT PRIMARY KEY, s TEXT)", "OK:0");
    for (int i = 0; i < 30; i++) {
        t("BEGIN", "OK:0");
        t("INSERT INTO rbig VALUES (1, 'a'), (2, 'b')", "OK:2");
        t("ROLLBACK", "OK:0");
    }
    t("BEGIN", "OK:0");
    for (int i = 0; i < 400; i++) {
        char q[96];
        snprintf(q, sizeof q, "INSERT INTO rbig VALUES (%d, REPEAT('x', 4000))", i);
        t(q, "OK:1");
    }
    t("ROLLBACK", "OK:0");
    t("SELECT COUNT(*) FROM rbig", "0");
    t("INSERT INTO rbig VALUES (1, 'a')", "OK:1");
    t("SELECT s FROM rbig", "a");
    // INSERT a più righe (R5): mappa dei duplicati del lotto presa grande e letterali in blocchi; il duplicato in fondo a
    // 1500 righe e uno su un UNIQUE fanno fallire tutto il lotto
    t("CREATE TABLE blk (id INT PRIMARY KEY, u VARCHAR(10) UNIQUE, n TINYINT)", "OK:0");
    {
        static char q[64000];
        for (int dup = 0; dup < 3; dup++) {
            int o = snprintf(q, sizeof q, "INSERT INTO blk VALUES ");
            for (int i = 0; i < 1500; i++)
                o += snprintf(q + o, sizeof q - (size_t)o, "%s(%d, 'u%d', %d)", i ? ", " : "",
                              dup == 0 && i == 1499 ? 0 : i, dup == 1 && i == 1499 ? 3 : i, i % 100);
            t(q, dup == 0 ? "ERR:Duplicate entry '0'" : dup == 1 ? "ERR:Duplicate entry 'u3'" : "OK:1500");
        }
    }
    t("SELECT COUNT(*), SUM(id), MAX(u), SUM(n) FROM blk", "1500|1124250|u999|74250");
    t("INSERT INTO blk VALUES (2000, 'z', 128)", "ERR:Value 128 is out of range for column 'n' (tinyint)");
    // buffer per query piccoli all'inizio (R6): crescono con testi oltre 1 KB, 4 KB e 64 KB (arena), molte righe e
    // colonne, join, UNION, WITH, EXPLAIN
    t("CREATE TABLE r6 (id INT PRIMARY KEY, s LONGTEXT, a INT, b INT)", "OK:0");
    t("INSERT INTO r6 VALUES (1, REPEAT('a', 1500), 1, 2), (2, REPEAT('b', 5000), 3, 4), (3, REPEAT('c', 70000), 5, 6)", "OK:3");
    for (int i = 4; i <= 40; i++) {
        char q[96];
        snprintf(q, sizeof q, "INSERT INTO r6 VALUES (%d, 'x%d', %d, %d)", i, i, i, i * 2);
        t(q, "OK:1");
    }
    {
        const char* qs[] = { "SELECT s, id FROM r6 WHERE id <= 3 ORDER BY id", "SELECT s, id FROM r6 WHERE id = 3",
                             "SELECT r6.s, x.id FROM r6 JOIN r6 x ON x.id = r6.id WHERE r6.id <= 3 ORDER BY 2",
                             "SELECT s, id FROM r6 WHERE id <= 2 UNION ALL SELECT s, id FROM r6 WHERE id = 3",
                             "WITH w AS (SELECT s, id FROM r6 WHERE id <= 3) SELECT s, id FROM w ORDER BY id",
                             "SELECT s, id FROM r6 ORDER BY id LIMIT 3" };
        const int lens[] = { 1500, 5000, 70000 };
        for (size_t k = 0; k < sizeof qs / sizeof *qs; k++) {
            QueryResult* r = db_execute(qs[k]);
            int one = k == 1;
            bool ok = r && r->success && r->num_rows == (one ? 1 : 3);
            for (int i = 0; ok && i < r->num_rows; i++) {
                const char* v = r->rows[i].cells[0].value;
                int want = lens[one ? 2 : i];
                ok = v && (int)strlen(v) == want && v[0] == "abc"[one ? 2 : i] && v[want - 1] == v[0] &&
                     atoi(r->rows[i].cells[1].value) == (one ? 3 : i + 1);
            }
            CHECK_SQL(ok, "R6 testi lunghi: %s", qs[k]);
            db_result_free(r);
        }
    }
    t("SELECT COUNT(*), SUM(LENGTH(s)) FROM r6", "40|76605");
    t("SELECT id, a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b, id FROM r6 WHERE id IN (39, 40) ORDER BY id DESC",
      "40|40|80|40|80|40|80|40|80|40|80|40|80|40|80|40|80|40|80|40;39|39|78|39|78|39|78|39|78|39|78|39|78|39|78|39|78|39|78|39");
    t("SELECT GROUP_CONCAT(s ORDER BY id SEPARATOR '') FROM r6 WHERE id BETWEEN 4 AND 40",
      "x4x5x6x7x8x9x10x11x12x13x14x15x16x17x18x19x20x21x22x23x24x25x26x27x28x29x30x31x32x33x34x35x36x37x38x39x40");
    t("SELECT x.s, y.s FROM r6 x JOIN r6 y ON y.a = x.b WHERE x.id BETWEEN 4 AND 20 ORDER BY x.id",
      "x4|x8;x5|x10;x6|x12;x7|x14;x8|x16;x9|x18;x10|x20;x11|x22;x12|x24;x13|x26;x14|x28;x15|x30;x16|x32;x17|x34;x18|x36;x19|x38;x20|x40");
    t("(SELECT s FROM r6 WHERE id = 4)", "x4");
    t("EXPLAIN SELECT s FROM r6 WHERE id = 4", "#3");
    // DISTINCT + ORDER BY: solo colonne restituite (posizione, alias, stessa colonna o espressione)
    t("SELECT DISTINCT v FROM c ORDER BY v", "30;50;100");
    t("SELECT DISTINCT v AS w FROM c ORDER BY w DESC", "100;50;30");
    t("SELECT DISTINCT v FROM c ORDER BY 1 DESC", "100;50;30");
    t("SELECT DISTINCT c.v, v + 1 FROM c ORDER BY v + 1", "30|31;50|51;100|101");
    t("SELECT DISTINCT v FROM c ORDER BY id", "ERR:must also appear in the SELECT list when DISTINCT is used");
    t("SELECT DISTINCT v FROM c ORDER BY v * 2", "ERR:must also appear in the SELECT list");
    t("SELECT v FROM c ORDER BY id", "100;50;30");
    // SAVEPOINT ripetuto con lo stesso nome: sostituisce, non riempie l'elenco (max 64)
    t("BEGIN", "OK:0");
    for (int i = 0; i < 100; i++) t("SAVEPOINT ciclo", "OK:0");
    t("UPDATE c SET v = 7 WHERE id = 2", "OK:1");
    t("ROLLBACK TO ciclo", "OK:0");
    t("SELECT v FROM c WHERE id = 2", "50");
    t("COMMIT", "OK:0");

    // ── origine delle colonne (griglia modificabile) ──
    t("USE tx", "OK:0");
    t("CREATE TABLE riga (k INT PRIMARY KEY, w VARCHAR(10))", "OK:0");
    t("INSERT INTO riga VALUES (1, 'a')", "OK:1");
    origin("SELECT * FROM c", "c.id|c.v");
    origin("SELECT v AS valore, v + 1, id FROM c x WHERE id > 0 ORDER BY id", "c.v|-|c.id");
    origin("SELECT c.id, r.w FROM c JOIN riga r ON r.k = c.id", "c.id|riga.w");
    origin("SELECT v, COUNT(*) FROM c GROUP BY v", "");
    origin("SELECT DISTINCT v FROM c", "");
    origin("SELECT id FROM c UNION SELECT k FROM riga", "");
    origin("SELECT * FROM (SELECT id FROM c) d", "-");
    origin("WITH q AS (SELECT id FROM c) SELECT id FROM q", "-");

    // ── testi lunghi (oltre i vecchi 511 byte): niente troncamenti, chiavi senza collisioni ──
    {
        char* A = longtext(1500, "-A");          // stessi 1500 caratteri iniziali, fine diversa
        char* B = longtext(1500, "-B");
        char* L = longtext(3000, "");
        t("CREATE DATABASE lunghi", "OK:0");
        t("USE lunghi", "OK:0");
        t("CREATE TABLE doc (id INT PRIMARY KEY, titolo VARCHAR(2000) UNIQUE, corpo TEXT)", "OK:0");
        t("CREATE INDEX i_corpo ON doc (corpo)", "OK:0");
        tl("INSERT INTO doc VALUES (1, '%s', 'x'), (2, '%s', 'y')", A, B, "OK:2");      // UNIQUE: non sono uguali
        tl("INSERT INTO doc VALUES (3, '%s', 'z')", A, NULL, "ERR:Duplicate");          // questo sì
        tl("INSERT INTO doc VALUES (4, 't', '%s')", L, NULL, "OK:1");
        t("SELECT id, LENGTH(titolo), LENGTH(corpo) FROM doc ORDER BY id", "1|1502|1;2|1502|1;4|1|3000");
        tl("SELECT id FROM doc WHERE titolo = '%s'", B, NULL, "2");                     // ricerca con l'indice UNIQUE
        tl("SELECT id FROM doc WHERE corpo = '%s'", L, NULL, "4");                      // e con CREATE INDEX
        t("SELECT COUNT(DISTINCT titolo), COUNT(*) FROM doc", "3|3");
        t("SELECT RIGHT(titolo, 2), COUNT(*) FROM doc GROUP BY titolo ORDER BY 1", "-A|1;-B|1;t|1");
        t("SELECT DISTINCT RIGHT(titolo, 1) FROM doc ORDER BY 1", "A;B;t");
        t("SELECT LENGTH(CONCAT(titolo, corpo, titolo)) FROM doc WHERE id = 4", "3002");
        t("SELECT LENGTH(UPPER(corpo)), RIGHT(UPPER(corpo), 3), LEFT(REVERSE(corpo), 3) FROM doc WHERE id = 4", "3000|HIJ|jih");
        t("SELECT LENGTH(REPLACE(corpo, 'a', 'AA')) FROM doc WHERE id = 4", "3116");
        t("SELECT RIGHT(MAX(titolo), 2), RIGHT(MIN(titolo), 2) FROM doc WHERE id < 3", "-B|-A");
        t("SELECT LENGTH((SELECT corpo FROM doc WHERE id = 4))", "3000");
        t("SELECT a.id, b.id FROM doc a JOIN doc b ON a.titolo = b.titolo ORDER BY a.id", "1|1;2|2;4|4");    // hash join
        t("SELECT COUNT(*) FROM doc WHERE titolo > 'abc'", "3");                          // intervallo: testi lunghi nell'indice
        t("SELECT COUNT(*) FROM doc WHERE titolo < 'abd'", "2");
        t("UPDATE doc SET titolo = CONCAT(titolo, '!') WHERE id = 1", "OK:1");
        t("SELECT RIGHT(titolo, 3) FROM doc WHERE id = 1", "-A!");
        tl("UPDATE doc SET titolo = '%s' WHERE id = 1", B, NULL, "ERR:Duplicate");
        // chiave composta e chiave esterna su testi lunghi
        t("CREATE TABLE coppia (a VARCHAR(2000), b VARCHAR(2000), PRIMARY KEY (a, b))", "OK:0");
        tl("INSERT INTO coppia VALUES ('%s', '%s')", A, B, "OK:1");
        tl("INSERT INTO coppia VALUES ('%s', '%s')", B, A, "OK:1");
        tl("INSERT INTO coppia VALUES ('%s', '%s')", A, B, "ERR:Duplicate");
        t("CREATE TABLE rif (t VARCHAR(2000) REFERENCES doc(titolo))", "OK:0");
        tl("INSERT INTO rif VALUES ('%s')", B, NULL, "OK:1");
        char* C = longtext(1500, "-C");
        tl("INSERT INTO rif VALUES ('%s')", C, NULL, "ERR:Foreign key");                // stesso inizio di A e B
        free(C);
        // trigger che costruisce un testo lungo
        t("CREATE TABLE nota (id INT, s TEXT)", "OK:0");
        t("CREATE TRIGGER lunga BEFORE INSERT ON nota FOR EACH ROW SET NEW.s = CONCAT(NEW.s, NEW.s, NEW.s)", "OK:0");
        char* M = longtext(1000, "-M");
        tl("INSERT INTO nota VALUES (1, '%s')", M, NULL, "OK:1");
        t("SELECT LENGTH(s), RIGHT(s, 2) FROM nota", "3006|-M");
        free(M);
        // assegnazione su sé stessa: il testo nuovo punta dentro quello vecchio (heap-use-after-free trovato dal fuzz)
        t("CREATE TABLE stesso (id INT, s VARCHAR(20), c CHAR(5))", "OK:0");
        t("CREATE TRIGGER stesso_t BEFORE INSERT ON stesso FOR EACH ROW BEGIN SET NEW.s = NEW.s; SET NEW.c = NEW.c; END", "OK:0");
        t("INSERT INTO stesso VALUES (1, 'ab', 'xy')", "OK:1");
        t("SELECT s, c FROM stesso", "ab|xy");
        // riga più grande di una pagina: va nelle pagine di overflow e si rilegge intera
        tl("INSERT INTO nota VALUES (2, CONCAT('%s', '%s'))", L, L, "OK:1");
        t("SELECT COUNT(*) FROM nota", "2");
        t("SELECT LENGTH(s) > 4096, RIGHT(s, 3) = RIGHT(SUBSTR(s, 1, LENGTH(s) / 3), 3) FROM nota WHERE id = 2", "1|1");
        free(A); free(B); free(L);
    }

    // ── trigger (basi di dati attive) ──
    t("CREATE DATABASE att", "OK:0");
    t("USE att", "OK:0");
    t("CREATE TABLE conto (id INT PRIMARY KEY, saldo INT NOT NULL)", "OK:0");
    t("CREATE TABLE movimento (id INT AUTO_INCREMENT PRIMARY KEY, conto INT, importo INT, nota VARCHAR(40))", "OK:0");
    t("CREATE TABLE log_saldo (conto INT, vecchio INT, nuovo INT)", "OK:0");
    t("CREATE TRIGGER no_scoperto BEFORE UPDATE OF saldo ON conto FOR EACH ROW WHEN (NEW.saldo < 0) "
      "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'Saldo negativo'", "OK:0");
    t("CREATE TRIGGER storico AFTER UPDATE ON conto FOR EACH ROW BEGIN INSERT INTO log_saldo VALUES (OLD.id, OLD.saldo, NEW.saldo); END", "OK:0");
    t("CREATE TRIGGER applica AFTER INSERT ON movimento FOR EACH ROW UPDATE conto SET saldo = saldo + NEW.importo WHERE id = NEW.conto", "OK:0");
    t("CREATE TRIGGER nota_default BEFORE INSERT ON movimento FOR EACH ROW BEGIN "
      "IF NEW.nota IS NULL THEN SET NEW.nota = 'n/d'; ELSEIF NEW.importo < 0 THEN SET NEW.nota = CONCAT('prelievo: ', NEW.nota); END IF; END", "OK:0");
    t("INSERT INTO conto VALUES (1, 100), (2, 0)", "OK:2");
    t("INSERT INTO movimento (conto, importo) VALUES (1, 50)", "OK:1");
    t("INSERT INTO movimento (conto, importo, nota) VALUES (1, -20, 'bancomat')", "OK:1");
    t("SELECT saldo FROM conto WHERE id = 1", "130");
    t("SELECT nota FROM movimento ORDER BY id", "n/d;prelievo: bancomat");
    t("SELECT * FROM log_saldo", "1|100|150;1|150|130");
    t("INSERT INTO movimento (conto, importo) VALUES (2, -10)", "ERR:Saldo negativo");     // rifiutato da no_scoperto
    t("SELECT COUNT(*) FROM movimento", "2");                                               // annullato per intero
    t("SELECT COUNT(*) FROM log_saldo", "2");
    t("UPDATE conto SET saldo = saldo - 1000 WHERE id = 1", "ERR:Saldo negativo");
    t("SELECT saldo FROM conto WHERE id = 1", "130");
    t("UPDATE conto SET id = 3 WHERE id = 2", "OK:1");                                     // OF saldo: no_scoperto non scatta
    t("SELECT COUNT(*) FROM log_saldo", "3");
    t("CREATE TABLE contatore (n INT)", "OK:0");
    t("INSERT INTO contatore VALUES (0)", "OK:1");
    t("CREATE TRIGGER conta AFTER DELETE ON movimento FOR EACH STATEMENT UPDATE contatore SET n = n + 1", "OK:0");
    t("DELETE FROM movimento", "OK:2");
    t("SELECT n FROM contatore", "1");                                                      // una volta per statement
    t("BEGIN", "OK:0");
    t("INSERT INTO movimento (conto, importo) VALUES (1, 5)", "OK:1");
    t("INSERT INTO movimento (conto, importo) VALUES (3, -100)", "ERR:Saldo negativo");
    t("COMMIT", "OK:0");
    t("SELECT saldo FROM conto ORDER BY id", "135;0");                                      // il primo INSERT resta
    t("SELECT COUNT(*) FROM movimento", "1");
    t("CREATE TABLE r (x INT)", "OK:0");
    t("CREATE TRIGGER ciclo AFTER INSERT ON r FOR EACH ROW INSERT INTO r VALUES (NEW.x + 1)", "OK:0");
    t("INSERT INTO r VALUES (1)", "ERR:nested too deeply");
    t("SELECT COUNT(*) FROM r", "0");
    t("DROP TRIGGER ciclo", "OK:0");
    t("DROP TRIGGER ciclo", "ERR:not found");
    t("CREATE TRIGGER bad AFTER INSERT ON r FOR EACH ROW SET NEW.x = 1", "ERR:only allowed in BEFORE");
    t("CREATE TRIGGER bad BEFORE INSERT ON nope FOR EACH ROW SIGNAL 'x'", "ERR:Table 'nope' not found");
    t("CREATE TRIGGER bad BEFORE INSERT ON r FOR EACH ROW WHEN (NEW.y > 0) SIGNAL 'x'", "ERR:Unknown column 'y'");
    t("CREATE TRIGGER bad BEFORE INSERT ON r FOR EACH ROW DROP TABLE r", "ERR:cannot create or drop tables");
    t("CREATE TRIGGER storico AFTER INSERT ON r FOR EACH ROW SIGNAL 'x'", "ERR:already exists");
    // i trigger scattano anche per le modifiche a cascata delle chiavi esterne
    t("CREATE TABLE pa (id INT PRIMARY KEY)", "OK:0");
    t("CREATE TABLE fi (id INT PRIMARY KEY, pid INT REFERENCES pa ON DELETE CASCADE ON UPDATE CASCADE)", "OK:0");
    t("CREATE TABLE registro (evento VARCHAR(30))", "OK:0");
    t("INSERT INTO pa VALUES (1), (2)", "OK:2");
    t("INSERT INTO fi VALUES (10, 1), (11, 1), (12, 2)", "OK:3");
    t("CREATE TRIGGER fi_del AFTER DELETE ON fi FOR EACH ROW INSERT INTO registro VALUES (CONCAT('cancellato ', OLD.id))", "OK:0");
    t("CREATE TRIGGER fi_upd BEFORE UPDATE OF pid ON fi FOR EACH ROW WHEN (NEW.pid = 99) SIGNAL 'pid 99 vietato'", "OK:0");
    t("DELETE FROM pa WHERE id = 1", "OK:1");
    t("SELECT evento FROM registro ORDER BY evento", "cancellato 10;cancellato 11");
    t("UPDATE pa SET id = 99 WHERE id = 2", "ERR:pid 99 vietato");
    t("SELECT id FROM pa", "2");
    t("UPDATE pa SET id = 3 WHERE id = 2", "OK:1");
    t("SELECT pid FROM fi", "3");
    t("SHOW TRIGGERS", "#7");
    t("SHOW TRIGGERS FROM conto", "#2");
    // come MySQL (P3.13: mysqldump): LIKE sul nome della tabella, FROM database, colonne di MySQL, SHOW CREATE TRIGGER
    t("SHOW TRIGGERS LIKE 'conto'", "#2");
    t("SHOW TRIGGERS LIKE 'nessuna'", "#0");
    t("SELECT COLUMN_NAME, JSON_EXTRACT(HISTOGRAM, '$.\"number-of-buckets-specified\"') FROM information_schema.COLUMN_STATISTICS "
      "WHERE SCHEMA_NAME = 'x' AND TABLE_NAME = 't'", "#0");   // (la query di mysqldump 8: nessun istogramma)
    t("FLUSH /*!40101 LOCAL */ TABLES", "OK:0");
    t("/*!40000 ALTER TABLE conto DISABLE KEYS */", "OK:0");   // (in ogni dump di mysqldump)
    t("/*!40000 ALTER TABLE conto ENABLE KEYS */", "OK:0");
    t("SELECT @@SQL_NOTES, @@sql_log_bin, @@gtid_mode", "1|1|OFF");
    // P4.4 fase 1: le variabili del binlog rispondono come un MySQL con log_bin = OFF
    t("SELECT @@log_bin, @@server_id, @@binlog_format, @@log_bin_trust_function_creators", "0|1|ROW|0");
    t("SELECT @@max_binlog_size, @@sync_binlog, @@binlog_checksum", "1073741824|1|CRC32");
    t("SHOW VARIABLES LIKE 'server_id'", "server_id|1");
    t("SHOW VARIABLES LIKE 'binlog_format'", "binlog_format|ROW");
    t("FLUSH PRIVILEGES", "OK:0");
    t("FLUSH TABLES WITH READ LOCK", "ERR:CONSISTENT SNAPSHOT");
    t("SHOW MASTER STATUS", "#0");
    t("SHOW BINARY LOG STATUS", "#0");
    t("SHOW TRIGGERS WHERE `Table` = 'conto' AND `Timing` IN ('BEFORE', 'AFTER')", "#2");
    t("SELECT COUNT(*) FROM information_schema.TRIGGERS WHERE EVENT_OBJECT_TABLE = 'conto' AND ACTION_STATEMENT NOT LIKE 'FOR EACH ROW%'", "2");
    {
        // lo split dell'editor tiene insieme BEGIN ... END di un trigger
        tests++;
        const char* script = "CREATE TRIGGER t1 AFTER INSERT ON r FOR EACH ROW BEGIN INSERT INTO r VALUES (1); "
                             "UPDATE r SET x = CASE WHEN x > 0 THEN 1 ELSE 0 END; END; SELECT 1; SELECT 2";
        int nr = 0;
        QueryResult** rs = db_execute_multi(script, &nr);
        if (nr != 3 || !rs[0] || !rs[0]->success) { failed++; printf("FAIL %d: trigger script split (%d)\n", tests, nr); }
        db_result_free_multi(rs, nr);
    }
    t("DROP TRIGGER t1", "OK:0");
    // ── linguaggio delle stored routine: variabili, cicli, cursori, handler, funzioni ──
    t("CREATE DATABASE rt", "OK:0");
    t("USE rt", "OK:0");
    t("CREATE TABLE prod (id INT PRIMARY KEY, nome VARCHAR(20), prezzo DECIMAL(6,2), qta INT)", "OK:0");
    t("INSERT INTO prod VALUES (1, 'penna', 1.50, 10), (2, 'quaderno', 3.20, 0), (3, 'zaino', 25.00, 2)", "OK:3");
    // funzioni: DECLARE, SET, WHILE, RETURN, tipi del risultato
    t("CREATE FUNCTION fatt(n INT) RETURNS BIGINT DETERMINISTIC BEGIN DECLARE r BIGINT DEFAULT 1; DECLARE i INT DEFAULT 2; "
      "WHILE i <= n DO SET r = r * i; SET i = i + 1; END WHILE; RETURN r; END", "OK:0");
    t("SELECT fatt(0), fatt(5), fatt(20)", "1|120|2432902008176640000");
    t("CREATE FUNCTION iva(p DECIMAL(6,2)) RETURNS DECIMAL(6,2) RETURN p * 1.22", "OK:0");
    t("SELECT nome, iva(prezzo) FROM prod WHERE iva(prezzo) > 1 ORDER BY id", "penna|1.83;quaderno|3.90;zaino|30.50");
    t("SELECT nome FROM prod WHERE iva(prezzo) > 2 ORDER BY id", "quaderno;zaino");
    t("SELECT fatt(3) + iva(10)", "18.20");
    t("CREATE FUNCTION giudizio(v INT) RETURNS VARCHAR(20) BEGIN "
      "CASE WHEN v >= 28 THEN RETURN 'ottimo'; WHEN v >= 24 THEN RETURN 'buono'; ELSE RETURN 'sufficiente'; END CASE; END", "OK:0");
    t("SELECT giudizio(30), giudizio(25), giudizio(18)", "ottimo|buono|sufficiente");
    t("CREATE FUNCTION segno(x INT) RETURNS INT BEGIN IF x > 0 THEN RETURN 1; ELSEIF x < 0 THEN RETURN -1; END IF; RETURN 0; END", "OK:0");
    t("SELECT segno(-4), segno(0), segno(9)", "-1|0|1");
    t("CREATE FUNCTION nullo() RETURNS INT RETURN NULL", "OK:0");
    t("SELECT nullo() IS NULL", "1");
    // REPEAT, LOOP con etichette, LEAVE e ITERATE
    t("CREATE FUNCTION dispari(n INT) RETURNS INT BEGIN DECLARE i, s INT DEFAULT 0; "
      "ciclo: LOOP SET i = i + 1; IF i > n THEN LEAVE ciclo; END IF; IF i % 2 = 0 THEN ITERATE ciclo; END IF; SET s = s + i; END LOOP ciclo; "
      "RETURN s; END", "OK:0");
    t("SELECT dispari(10)", "25");
    t("CREATE FUNCTION cifre(n BIGINT) RETURNS INT BEGIN DECLARE c INT DEFAULT 0; REPEAT SET c = c + 1; SET n = n DIV 10; UNTIL n = 0 END REPEAT; RETURN c; END", "OK:0");
    t("SELECT cifre(7), cifre(12345)", "1|5");
    // errori delle funzioni
    t("CREATE FUNCTION senza() RETURNS INT BEGIN DECLARE x INT; END", "ERR:No RETURN found");
    t("CREATE FUNCTION tabella() RETURNS INT BEGIN SELECT * FROM prod; RETURN 1; END", "OK:0");
    t("SELECT tabella()", "ERR:Not allowed to return a result set");
    t("SELECT fatt(1, 2)", "ERR:expects 1 argument");
    t("CREATE FUNCTION giro(n INT) RETURNS INT RETURN giro(n + 1)", "OK:0");
    t("SELECT giro(1)", "ERR:nested too deeply");
    t("CREATE FUNCTION indefinita() RETURNS INT BEGIN SET y = 1; RETURN 1; END", "OK:0");
    t("SELECT indefinita()", "ERR:Undeclared variable: y");
    t("DROP FUNCTION tabella", "OK:0");
    t("DROP FUNCTION giro", "OK:0");
    t("DROP FUNCTION indefinita", "OK:0");
    t("DROP FUNCTION nessuna", "ERR:Function 'nessuna' not found");
    t("DROP FUNCTION IF EXISTS nessuna", "OK:0");
    // procedure: SELECT ... INTO, OUT / INOUT, @variabili, CALL annidate con variabili locali
    t("CREATE PROCEDURE scorte(IN pid INT, OUT n INT, INOUT tot DECIMAL(8,2)) BEGIN "
      "SELECT qta INTO n FROM prod WHERE id = pid; SET tot = tot + (SELECT prezzo * qta FROM prod WHERE id = pid); END", "OK:0");
    t("SET @tot = 100", "OK:0");
    t("CALL scorte(1, @n, @tot)", "OK:0");
    t("SELECT @n, @tot", "10|115.00");
    t("CALL scorte(3, @n, 5)", "ERR:OUT or INOUT argument 3");
    t("CREATE PROCEDURE totale(OUT somma DECIMAL(8,2)) BEGIN DECLARE n INT; DECLARE t DECIMAL(8,2) DEFAULT 0; "
      "CALL scorte(1, n, t); CALL scorte(3, n, t); SET somma = t; END", "OK:0");
    t("CALL totale(@s)", "OK:0");
    t("SELECT @s", "65.00");
    // cursore con handler NOT FOUND (lo schema classico)
    t("CREATE PROCEDURE elenco(OUT testo VARCHAR(200)) BEGIN DECLARE fine INT DEFAULT 0; DECLARE v VARCHAR(20); "
      "DECLARE c CURSOR FOR SELECT nome FROM prod WHERE qta > 0 ORDER BY nome; DECLARE CONTINUE HANDLER FOR NOT FOUND SET fine = 1; "
      "SET testo = ''; OPEN c; leggi: LOOP FETCH c INTO v; IF fine THEN LEAVE leggi; END IF; SET testo = CONCAT(testo, v, ';'); END LOOP; CLOSE c; END", "OK:0");
    t("CALL elenco(@e)", "OK:0");
    t("SELECT @e", "penna;zaino;");
    t("CREATE PROCEDURE fetch_oltre() BEGIN DECLARE v INT; DECLARE c CURSOR FOR SELECT id FROM prod WHERE id = 1; OPEN c; FETCH c INTO v; FETCH c INTO v; END", "OK:0");
    t("CALL fetch_oltre()", "ERR:No data");
    // handler: CONTINUE per un errore, EXIT, SELECT ... INTO senza righe (NOT FOUND)
    t("CREATE PROCEDURE prova_dup(OUT esito VARCHAR(30)) BEGIN DECLARE CONTINUE HANDLER FOR SQLEXCEPTION SET esito = 'errore gestito'; "
      "SET esito = 'ok'; INSERT INTO prod VALUES (1, 'doppio', 1, 1); END", "OK:0");
    t("CALL prova_dup(@x)", "OK:0");
    t("SELECT @x", "errore gestito");
    t("CREATE PROCEDURE prova_exit(OUT esito INT) BEGIN SET esito = 1; BEGIN DECLARE EXIT HANDLER FOR SQLSTATE '23000' SET esito = esito + 10; "
      "INSERT INTO prod VALUES (1, 'doppio', 1, 1); SET esito = 1000; END; SET esito = esito + 100; END", "OK:0");
    t("CALL prova_exit(@x)", "OK:0");
    t("SELECT @x", "111");
    t("CREATE PROCEDURE cerca(IN pid INT, OUT q INT) BEGIN DECLARE EXIT HANDLER FOR NOT FOUND SET q = -1; SELECT qta INTO q FROM prod WHERE id = pid; END", "OK:0");
    t("CALL cerca(3, @q)", "OK:0");
    t("SELECT @q", "2");
    t("CALL cerca(99, @q)", "OK:0");
    t("SELECT @q", "-1");
    t("CREATE PROCEDURE rilancia() BEGIN DECLARE EXIT HANDLER FOR SQLEXCEPTION RESIGNAL; SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'fermato'; END", "OK:0");
    t("CALL rilancia()", "ERR:fermato");
    // tabelle TEMPORARY: create nella procedura, sparite alla fine della CALL
    t("CREATE PROCEDURE riassunto() BEGIN CREATE TEMPORARY TABLE tmp_p (id INT PRIMARY KEY); "
      "INSERT INTO tmp_p SELECT id FROM prod WHERE qta > 0; SELECT COUNT(*) AS n FROM tmp_p; END", "OK:0");
    t("CALL riassunto()", "2");
    t("CALL riassunto()", "2");                                              // ricreata senza errori
    t("SELECT * FROM tmp_p", "ERR:");
    // variabili di sessione e operatori
    t("SET @a = 2, @b := @a * 10", "OK:0");
    t("SELECT @a, @b, @mai_assegnata", "2|20|NULL");
    t("SELECT @c := 7, @c + 1", "7|8");
    t("SELECT id INTO @primo FROM prod ORDER BY id LIMIT 1", "OK:1");
    t("SELECT @primo", "1");
    t("SELECT nome FROM prod WHERE id > @primo ORDER BY id", "quaderno;zaino");
    t("SELECT @@version LIKE '8.0%', @@autocommit", "1|1");
    t("SELECT 12 & 10, 12 | 3, 6 ^ 3, ~0, 1 << 10, 1024 >> 3", "8|15|5|18446744073709551615|1024|128");
    t("SELECT NULL <=> NULL, 1 <=> NULL, 2 <=> 2, 1 XOR 1, 1 XOR 0", "1|0|1|0|1");
    t("SELECT 'ab' || 'cd', NULL || 'x'", "abcd|NULL");
    t("SELECT 1 && 0, !0, 5 IS TRUE, 0 IS NOT TRUE, NULL IS UNKNOWN", "0|1|1|1|1");
    t("SELECT 1 IS DISTINCT FROM NULL, NULL IS NOT DISTINCT FROM NULL", "1|1");
    t("SELECT id FROM prod WHERE qta & 2 ORDER BY id", "1;3");
    // trigger con variabili locali
    t("CREATE TABLE storico (id INT, nota VARCHAR(40))", "OK:0");
    t("CREATE TRIGGER prod_ins AFTER INSERT ON prod FOR EACH ROW BEGIN DECLARE n INT; "
      "SELECT COUNT(*) INTO n FROM prod; INSERT INTO storico VALUES (NEW.id, CONCAT('prodotti: ', n)); END", "OK:0");
    t("INSERT INTO prod VALUES (4, 'gomma', 0.50, 7)", "OK:1");
    t("SELECT nota FROM storico", "prodotti: 4");
    t("DROP TRIGGER prod_ins", "OK:0");
    // ── aggregati, finestre, sintassi standard e di MySQL / PostgreSQL ──
    t("CREATE TABLE dip (id INT PRIMARY KEY, nome VARCHAR(30), rep VARCHAR(20), stip DECIMAL(8,2))", "OK:0");
    t("INSERT INTO dip VALUES (1,'Ada','IT',3000),(2,'Bruno','IT',2500),(3,'Carla','HR',2800),(4,'Dario','HR',NULL),(5,'Elena','IT',2600)", "OK:5");
    t("SELECT rep, STRING_AGG(nome, ', ' ORDER BY nome DESC) FROM dip GROUP BY rep ORDER BY rep", "HR|Dario, Carla;IT|Elena, Bruno, Ada");
    t("SELECT LISTAGG(nome, '/') WITHIN GROUP (ORDER BY nome) FROM dip WHERE rep = 'HR'", "Carla/Dario");
    t("SELECT ROUND(STDDEV(stip), 2), ROUND(STDDEV_SAMP(stip), 2), VARIANCE(stip), VAR_SAMP(stip) FROM dip WHERE rep = 'IT'", "216.02|264.58|46666.6666666667|70000");
    t("SELECT BIT_AND(id), BIT_OR(id), BIT_XOR(id), BOOL_AND(id > 0), BOOL_OR(id > 4), EVERY(id > 1) FROM dip", "0|7|1|1|1|0");
    // insieme vuoto, una sola riga, NULL e DISTINCT, per gruppo e senza (passano dallo stesso accumulatore del join a blocchi)
    t("SELECT BIT_AND(id), BIT_OR(id), BIT_XOR(id), STDDEV(stip), BOOL_AND(id > 0) FROM dip WHERE id > 9", "18446744073709551615|0|0|NULL|NULL");
    t("SELECT VAR_SAMP(stip), VAR_POP(stip), STDDEV_SAMP(stip) FROM dip WHERE id = 1", "NULL|0|NULL");
    t("SELECT rep, VARIANCE(DISTINCT stip), BIT_OR(DISTINCT id % 2), COUNT(stip) FROM dip GROUP BY rep ORDER BY rep", "HR|0|1|1;IT|46666.6666666667|1|3");
    t("SELECT JSON_ARRAYAGG(nome), JSON_OBJECTAGG(id, rep) FROM dip WHERE id < 3", "[\"Ada\", \"Bruno\"]|{\"1\": \"IT\", \"2\": \"IT\"}");
    t("SELECT rep, JSON_ARRAYAGG(stip), JSON_OBJECTAGG(nome, id) FROM dip GROUP BY rep HAVING JSON_LENGTH(JSON_ARRAYAGG(stip)) > 1 ORDER BY rep",
      "HR|[2800.00, null]|{\"Carla\": 3, \"Dario\": 4};IT|[3000.00, 2500.00, 2600.00]|{\"Ada\": 1, \"Bruno\": 2, \"Elena\": 5}");
    t("SELECT JSON_ARRAYAGG(id) FROM dip WHERE id > 9", "NULL");
    t("SELECT JSON_OBJECTAGG(stip, id) FROM dip", "ERR:JSON_OBJECTAGG key is NULL");
    t("SELECT COUNT(*) FILTER (WHERE stip > 2500), SUM(stip) FILTER (WHERE rep = 'IT') FROM dip", "3|8100.00");
    t("SELECT nome, PERCENT_RANK() OVER (ORDER BY id), CUME_DIST() OVER (ORDER BY id), NTH_VALUE(nome, 2) OVER (ORDER BY id) FROM dip WHERE id <= 3 ORDER BY id",
      "Ada|0|0.333333333333333|NULL;Bruno|0.5|0.666666666666667|Bruno;Carla|1|1|Bruno");
    t("SELECT nome, RANK() OVER w FROM dip WHERE stip IS NOT NULL WINDOW w AS (PARTITION BY rep ORDER BY stip DESC) ORDER BY rep, stip DESC", "Carla|1;Ada|1;Elena|2;Bruno|3");
    t("SELECT nome, RANK() OVER x FROM dip", "ERR:Unknown window name");
    t("SELECT id FROM dip ORDER BY stip NULLS LAST, id", "2;5;3;1;4");
    t("SELECT id FROM dip ORDER BY stip DESC NULLS FIRST", "4;1;3;5;2");
    t("SELECT id FROM dip ORDER BY id OFFSET 1 ROWS FETCH NEXT 2 ROWS ONLY", "2;3");
    t("SELECT id FROM dip ORDER BY id FETCH FIRST 1 ROW ONLY", "1");
    t("SELECT nome FROM dip WHERE (rep, stip) IN (('IT', 3000), ('HR', 2800)) ORDER BY id", "Ada;Carla");
    t("SELECT nome FROM dip WHERE (id, rep) = (2, 'IT')", "Bruno");
    t("SELECT nome FROM dip WHERE (id, rep) <> (2, 'IT') AND id < 3", "Ada");
    // P4.31: righe confrontate in ordine lessicografico, ROW(...), righe a sinistra di una sottoquery
    t("SELECT nome FROM dip WHERE (id, rep) < (2, 'IT')", "Ada");
    t("SELECT (1, 2) < (1, 3), (2, 0) > (1, 9), (1, 2) <= (1, 2), (1, 2, 3) >= (1, 2, 4), (1, NULL) < (2, 0)", "1|1|1|0|1");
    t("SELECT ROW(1, 2) = ROW(1, 2), ROW(1, 2) IN (ROW(1, 2), ROW(3, 4))", "1|1");
    t("SELECT (1, 2) < (1, 2, 3)", "ERR:same number of values");
    t("SELECT nome FROM dip WHERE (id, rep) = (SELECT 2, 'IT')", "Bruno");
    t("SELECT nome FROM dip WHERE (rep, stip) IN (SELECT rep, MAX(stip) FROM dip GROUP BY rep) ORDER BY id", "Ada;Carla");
    t("SELECT COUNT(*) FROM dip WHERE (id, rep) NOT IN (SELECT 2, 'IT')", "4");
    t("SELECT (1, NULL) IN (SELECT 1, 2), (1, NULL) IN (SELECT 2, 2), (1, 2) NOT IN (SELECT 1, NULL)", "NULL|0|NULL");
    t("SELECT nome FROM dip WHERE (id, rep) IN (SELECT id FROM dip)", "ERR:Operand should contain 2 column(s)");
    t("SELECT y FROM (VALUES (1, 'a'), (2, 'b')) AS v(x, y) ORDER BY x DESC", "b;a");
    t("VALUES (1, 2), (3, 4)", "1|2;3|4");
    t("VALUES ROW(1, 2), ROW(3, 4) ORDER BY 1 DESC", "3|4;1|2");
    t("CREATE TABLE vrow (a INT, b INT)", "OK:0");
    t("INSERT INTO vrow VALUES ROW(1, 2), ROW(3, 4)", "OK:2");
    t("SELECT SUM(a + b) FROM vrow", "10");
    t("SELECT t.k FROM (SELECT id, nome FROM dip) AS t(k, n) WHERE t.k = 1", "1");
    t("TABLE dip ORDER BY id DESC LIMIT 1", "5|Elena|IT|2600.00");
    t("SELECT nome FROM dip USE INDEX (PRIMARY) WHERE id = 1", "Ada");
    t("SELECT a.nome FROM dip AS a FORCE INDEX (PRIMARY) JOIN dip b IGNORE INDEX (PRIMARY) ON b.id = a.id WHERE a.id = 2", "Bruno");
    t("CREATE TABLE dip_it AS SELECT id, nome, stip FROM dip WHERE rep = 'IT'", "OK:3");
    t("SELECT nome, stip FROM dip_it ORDER BY id", "Ada|3000.00;Bruno|2500.00;Elena|2600.00");
    t("CREATE TABLE dip2 LIKE dip", "OK:0");
    t("INSERT INTO dip2 VALUES (1, 'x', 'y', 1.5)", "OK:1");
    t("SELECT stip FROM dip2", "1.50");
    t("INSERT INTO dip2 VALUES (1, 'z', 'y', 1)", "ERR:Duplicate");                 // la chiave primaria è stata copiata
    t("ALTER TABLE dip2 ADD COLUMN nota TEXT AFTER nome", "OK:0");
    t("RENAME TABLE dip2 TO dip3", "OK:0");
    t("DROP TABLE IF EXISTS dip3, dip_it, nessuna", "OK:0");
    t("SELECT COUNT(*) FROM dip3", "ERR:");
    t("LOCK TABLES dip READ", "OK:0");
    t("UNLOCK TABLES", "OK:0");
    t("SHOW VARIABLES LIKE 'version_c%'", "version_comment|SegVault;version_compile_os|SegVault");
    // funzioni JSON, di testo e di date
    t("SELECT JSON_SET('{\"a\":1}', '$.b', 2, '$.a', 'x')", "{\"a\": \"x\", \"b\": 2}");
    t("SELECT JSON_INSERT('{\"a\":1}', '$.a', 5, '$.c', JSON_ARRAY(1, 2)), JSON_REPLACE('{\"a\":1}', '$.a', 9, '$.z', 1)", "{\"a\": 1, \"c\": [1, 2]}|{\"a\": 9}");
    t("SELECT JSON_REMOVE('{\"a\":1,\"b\":[1,2,3]}', '$.b[1]', '$.a'), JSON_ARRAY_APPEND('[1,2]', '$', 3)", "{\"b\": [1, 3]}|[1, 2, 3]");
    // forma normalizzata di MySQL anche per JSON_EXTRACT, -> e CAST AS JSON (CR-B9)
    t("SELECT JSON_EXTRACT('{\"a\":{\"x\":1,\"y\":[1,2]}}', '$.a'), '{\"a\" : [ 1,2 ]}' -> '$.a', CAST('{\"k\":\"p, q\"}' AS JSON)",
      "{\"x\": 1, \"y\": [1, 2]}|[1, 2]|{\"k\": \"p, q\"}");
    t("SELECT CAST('abc' AS JSON)", "ERR:Invalid JSON text");
    t("SELECT JSON_ARRAY_INSERT('[\"a\", {\"b\": [1, 2]}, [3, 4]]', '$[1]', 'x', '$[100]', 'z', '$[2].b[0]', 0)",
      "[\"a\", \"x\", {\"b\": [0, 1, 2]}, [3, 4], \"z\"]");
    t("SELECT JSON_ARRAY_INSERT('{\"a\":1}', '$.a', 2)", "ERR:");
    t("SELECT JSON_MERGE_PRESERVE('{ \"a\": 1, \"b\": 2 }', '{ \"a\": 3, \"c\": 4 }', '{ \"a\": 5 }'), JSON_MERGE('[1, 2]', '{\"id\": 47}'), JSON_MERGE_PRESERVE('1', 'true')",
      "{\"a\": [1, 3, 5], \"b\": 2, \"c\": 4}|[1, 2, {\"id\": 47}]|[1, true]");
    t("SELECT JSON_KEYS('{\"a\":1,\"b\":2}'), JSON_CONTAINS('[1,2,3]', '2'), JSON_CONTAINS('{\"a\":1,\"b\":2}', '{\"a\":1}'), JSON_CONTAINS('[1]', '5')", "[\"a\", \"b\"]|1|1|0");
    t("SELECT JSON_CONTAINS_PATH('{\"a\":1}', 'one', '$.a', '$.z'), JSON_CONTAINS_PATH('{\"a\":1}', 'all', '$.a', '$.z')", "1|0");
    t("SELECT JSON_SEARCH('{\"x\":[\"ab\",\"cd\"]}', 'one', 'c%'), JSON_SEARCH('{\"x\":\"q\"}', 'one', 'z')", "\"$.x[1]\"|NULL");
    t("SELECT JSON_DEPTH('[1,[2]]'), JSON_MERGE_PATCH('{\"a\":1,\"b\":2}', '{\"b\":null,\"c\":3}'), JSON_QUOTE('a\"b')", "3|{\"a\": 1, \"c\": 3}|\"a\\\"b\"");
    t("SELECT INITCAP('ciao mondo'), SPLIT_PART('a,b,c', ',', 2), SPLIT_PART('a,b,c', ',', -1), TRANSLATE('abcd', 'ab', 'x'), CHR(65)", "Ciao Mondo|b|c|xcd|A");
    t("SELECT CONV('ff', 16, 10), CONV(255, 10, 2), SOUNDEX('Robert'), SOUNDEX('Rupert')", "255|11111111|R163|R163");
    t("SELECT OVERLAY('abcdef' PLACING 'XY' FROM 2 FOR 3), STARTS_WITH('ciao', 'ci'), REGEXP_COUNT('a1b22c333', '[0-9]+')", "aXYef|1|3");
    {   // nomi degli oggetti nuovi: niente backtick né caratteri di controllo (la GUI, i dump e le statistiche
        // mettono i nomi tra backtick: 'x`; DROP DATABASE ...' come nome di database usciva dalle virgolette)
        t("CREATE DATABASE 'x`; DROP DATABASE rt; --'", "ERR:Invalid database name");
        t("CREATE DATABASE ``", "ERR:Invalid database name");
        t("CREATE DATABASE nm", "OK:0");
        t("USE nm", "OK:0");
        t("CREATE TABLE `a\nb` (id INT)", "ERR:Invalid table");
        t("CREATE TABLE t1 (`c\td` INT)", "ERR:Invalid table, column");
        t("CREATE TABLE t2 AS SELECT 1 AS 'p`q'", "ERR:Invalid table, column");
        t("CREATE TABLE `x; DROP DATABASE rt; --` (id INT, `a b` INT)", "OK:0");   // legali come in MySQL
        t("CREATE INDEX 'i`j' ON `x; DROP DATABASE rt; --` (id)", "ERR:Invalid index name");
        t("ALTER TABLE `x; DROP DATABASE rt; --` RENAME COLUMN id TO `a\rb`", "ERR:Invalid column name");
        t("ALTER TABLE `x; DROP DATABASE rt; --` ADD COLUMN `z\x01` INT", "ERR:Invalid column name");
        t("ALTER TABLE `x; DROP DATABASE rt; --` RENAME TO `t\n`", "ERR:Invalid table name");
        t("ALTER TABLE `x; DROP DATABASE rt; --` ADD CONSTRAINT `k\n` CHECK (id > 0)", "ERR:Invalid constraint name");
        t("CREATE VIEW `v\n` AS SELECT 1", "ERR:Invalid view name");
        t("CREATE SEQUENCE `s\n`", "ERR:Invalid sequence name");
        t("CREATE PROCEDURE `p\n`() BEGIN SELECT 1; END", "ERR:Invalid procedure name");
        t("SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = 'nm'", "1");
        t("USE rt", "OK:0");
        t("DROP DATABASE nm", "OK:0");
    }
    {   // P3.12: chiavi fino a 16 colonne come MySQL (erano 8): PRIMARY KEY, UNIQUE, FOREIGN KEY, KEY
        static char q[4000];
        int k = snprintf(q, sizeof(q), "CREATE TABLE k16 (");
        for (int i = 0; i < 16; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sc%d INT", i ? ", " : "", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, ", PRIMARY KEY (c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11)");
        k += snprintf(q + k, sizeof(q) - (size_t)k, ", UNIQUE KEY uq (c0");
        for (int i = 1; i < 16; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", c%d", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, "), KEY kk (c15, c14, c13, c12, c11, c10, c9, c8, c7, c6))");
        t(q, "OK:0");
        t("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)", "OK:1");
        t("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,0,0,0,0)", "ERR:uplicate");     // PRIMARY KEY di 12 colonne
        t("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,99,13,14,15,16)", "OK:1");         // diversa all'11ª colonna
        k = snprintf(q, sizeof(q), "CREATE TABLE f10 (id INT PRIMARY KEY");
        for (int i = 0; i < 12; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", r%d INT", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, ", FOREIGN KEY (r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11) REFERENCES k16 (c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11))");
        t(q, "OK:0");
        t("INSERT INTO f10 VALUES (1, 1,2,3,4,5,6,7,8,9,10,11,12)", "OK:1");
        t("INSERT INTO f10 VALUES (2, 1,2,3,4,5,6,7,8,9,10,11,77)", "ERR:oreign");
        k = snprintf(q, sizeof(q), "CREATE TABLE k17 (");
        for (int i = 0; i < 17; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sc%d INT", i ? ", " : "", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, ", KEY (c0");
        for (int i = 1; i < 17; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", c%d", i);
        snprintf(q + k, sizeof(q) - (size_t)k, "))");
        t(q, "ERR:Too many columns in the key (max 16)");
        // k16 e f10 restano: si ricontrollano dopo il riavvio (chiavi a 16 colonne nel formato v8 del catalogo)
    }
    {   // P3.12: 20 indici e 20 chiavi esterne in un CREATE TABLE come quelli di mysqldump (erano 16 + 16); MERGE largo
        static char q[30000];
        t("CREATE TABLE par (id INT PRIMARY KEY)", "OK:0");
        t("INSERT INTO par VALUES (1), (2)", "OK:2");
        int k = snprintf(q, sizeof(q), "CREATE TABLE many (id INT PRIMARY KEY");
        for (int i = 0; i < 20; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", f%d INT", i);
        for (int i = 0; i < 20; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", KEY `ix%d` (`f%d`)", i, i);
        for (int i = 0; i < 20; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", CONSTRAINT `fk%d` FOREIGN KEY (`f%d`) REFERENCES `par` (`id`)", i, i);
        snprintf(q + k, sizeof(q) - (size_t)k, ")");
        t(q, "OK:0");
        t("SELECT COUNT(DISTINCT index_name) FROM information_schema.statistics WHERE table_name = 'many'", "21");
        t("INSERT INTO many (id, f19) VALUES (1, 2)", "OK:1");
        t("INSERT INTO many (id, f19) VALUES (2, 9)", "ERR:oreign");
        k = snprintf(q, sizeof(q), "CREATE TABLE toomany (id INT");
        for (int i = 0; i < 65; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", KEY (id)");
        snprintf(q + k, sizeof(q) - (size_t)k, ")");
        t(q, "ERR:Too many indexes (max 64)");
        // MERGE: 40 colonne e 10 clausole WHEN (erano 32 e 8)
        k = snprintf(q, sizeof(q), "CREATE TABLE mg (id INT PRIMARY KEY");
        for (int i = 0; i < 40; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", m%d INT", i);
        snprintf(q + k, sizeof(q) - (size_t)k, ")");
        t(q, "OK:0");
        k = snprintf(q, sizeof(q), "MERGE INTO mg USING par s ON mg.id = s.id");
        for (int w = 0; w < 9; w++) k += snprintf(q + k, sizeof(q) - (size_t)k, " WHEN MATCHED AND s.id = %d THEN DELETE", 100 + w);
        k += snprintf(q + k, sizeof(q) - (size_t)k, " WHEN NOT MATCHED THEN INSERT (id");
        for (int i = 0; i < 40; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", m%d", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, ") VALUES (s.id");
        for (int i = 0; i < 40; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", %d", i);
        snprintf(q + k, sizeof(q) - (size_t)k, ")");
        t(q, "OK:2");
        t("SELECT SUM(m39), COUNT(*) FROM mg", "78|2");
        t("DROP TABLE mg", "OK:0");
        t("DROP TABLE many", "OK:0");
        t("DROP TABLE par", "OK:0");
    }
    {   // P3.12: ORDER BY con più di 8 espressioni, GROUP BY con più di 16; ROLLUP oltre 32 è un errore chiaro
        static char q[8000];
        t("CREATE TABLE og (a INT, b INT)", "OK:0");
        t("INSERT INTO og VALUES (1, 2), (1, 1), (2, 5)", "OK:3");
        int k = snprintf(q, sizeof(q), "SELECT a, b FROM og ORDER BY a DESC");
        for (int i = 0; i < 20; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", a + %d", i);
        snprintf(q + k, sizeof(q) - (size_t)k, ", b");
        t(q, "2|5;1|1;1|2");
        k = snprintf(q, sizeof(q), "SELECT a, COUNT(*) FROM og GROUP BY a");
        for (int i = 0; i < 40; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", a * %d", i + 2);
        snprintf(q + k, sizeof(q) - (size_t)k, " ORDER BY a");
        t(q, "1|2;2|1");
        k = snprintf(q, sizeof(q), "SELECT COUNT(*) FROM og GROUP BY a");
        for (int i = 0; i < 40; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", a * %d", i + 2);
        snprintf(q + k, sizeof(q) - (size_t)k, " WITH ROLLUP");
        t(q, "ERR:up to 32 GROUP BY expressions");
        t("SELECT a, b FROM og UNION ALL SELECT b, a FROM og ORDER BY 1, 2, 1, 2, 1, 2, 1, 2, 1, 2 LIMIT 2", "1|1;1|1");
        t("DROP TABLE og", "OK:0");
    }
    {   // diario degli indici: un ROLLBACK riporta indietro gli indici in memoria invece di buttarli
        t("CREATE TABLE ij (id INT PRIMARY KEY, u VARCHAR(10) UNIQUE, v INT)", "OK:0");
        t("INSERT INTO ij VALUES (1, 'a', 10), (2, 'b', 20), (3, 'c', 30)", "OK:3");
        t("SELECT v FROM ij WHERE id = 2", "20");                     // indice costruito
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (4, 'd', 40)", "OK:1");
        t("DELETE FROM ij WHERE id = 1", "OK:1");
        t("UPDATE ij SET id = 20, u = 'bb' WHERE id = 2", "OK:1");
        t("SELECT v FROM ij WHERE id = 20", "20");
        t("ROLLBACK", "OK:0");
        t("SELECT COUNT(*) FROM ij WHERE id = 4", "0");                // aggiunta annullata
        t("SELECT v FROM ij WHERE id = 1", "10");                     // cancellazione annullata
        t("SELECT v FROM ij WHERE u = 'a'", "10");
        t("SELECT v FROM ij WHERE id = 2", "20");                     // chiave cambiata e rimessa
        t("SELECT COUNT(*) FROM ij WHERE id = 20", "0");
        t("SELECT COUNT(*) FROM ij WHERE u = 'bb'", "0");
        t("INSERT INTO ij VALUES (4, 'd', 41)", "OK:1");              // nessuna chiave fantasma rimasta
        t("INSERT INTO ij VALUES (5, 'a', 50)", "ERR:uplicate");      // la chiave rimessa è viva
        // ROLLBACK TO: solo le modifiche dopo il savepoint
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (6, 'f', 60)", "OK:1");
        t("SAVEPOINT s1", "OK:0");
        t("INSERT INTO ij VALUES (7, 'g', 70)", "OK:1");
        t("DELETE FROM ij WHERE id = 3", "OK:1");
        t("ROLLBACK TO SAVEPOINT s1", "OK:0");
        t("SELECT v FROM ij WHERE id = 6", "60");
        t("SELECT COUNT(*) FROM ij WHERE id = 7", "0");
        t("SELECT v FROM ij WHERE id = 3", "30");
        t("COMMIT", "OK:0");
        t("SELECT v FROM ij WHERE id = 6", "60");
        // statement che fallisce a metà (la seconda riga è un duplicato): le righe già messe tornano indietro
        t("INSERT INTO ij VALUES (8, 'h', 80), (1, 'zz', 0)", "ERR:uplicate");
        t("SELECT COUNT(*) FROM ij WHERE id = 8", "0");
        t("INSERT INTO ij VALUES (8, 'h', 80)", "OK:1");
        // indice costruito dentro la transazione, dopo le modifiche: scartato al ROLLBACK (non ha diario)
        // (una CALL segna la transazione come un DDL ma non fa commit implicito)
        t("CREATE PROCEDURE ij_p() SELECT 1", "OK:0");
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (9, 'i', 90)", "OK:1");
        t("CALL ij_p()", "1");
        t("SELECT id FROM ij WHERE v = 90", "9");
        t("ROLLBACK", "OK:0");
        t("SELECT COUNT(*) FROM ij WHERE id = 9", "0");
        t("INSERT INTO ij VALUES (9, 'i', 91)", "OK:1");
        t("DROP PROCEDURE ij_p", "OK:0");
        // commit implicito: le righe scritte prima di un DDL restano anche dopo ROLLBACK (prima sparivano mentre la
        // tabella nuova restava); BEGIN dentro una transazione fa commit e ne apre un'altra
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (20, 't', 200)", "OK:1");
        t("CREATE TABLE ij_dummy (x INT)", "OK:0");
        t("INSERT INTO ij VALUES (21, 'u', 210)", "OK:1");
        t("ROLLBACK", "OK:0");
        t("SELECT COUNT(*) FROM ij WHERE id IN (20, 21)", "2");
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (22, 'v', 220)", "OK:1");
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (23, 'w', 230)", "OK:1");
        t("ROLLBACK", "OK:0");
        t("SELECT GROUP_CONCAT(id ORDER BY id) FROM ij WHERE id IN (22, 23)", "22");
        t("BEGIN", "OK:0");
        t("INSERT INTO ij VALUES (24, 'x', 240)", "OK:1");
        t("CREATE TEMPORARY TABLE ij_tmp (x INT)", "OK:0");
        t("ROLLBACK", "OK:0");
        t("SELECT COUNT(*) FROM ij WHERE id = 24", "0");
        t("DROP TABLE IF EXISTS ij_dummy", "OK:0");
        t("DROP TABLE ij", "OK:0");
    }
    {   // riordino dei join (P1.13) con SELECT * su più di 8 colonne: l'espansione scriveva oltre la lista delle
        // colonne (heap overflow, visto con ASan); oltre 64 colonne il riordino era saltato
        static char q[300];
        t("CREATE TABLE rb (id INT PRIMARY KEY, a1 INT, a2 INT, a3 INT, a4 INT, a5 INT, a6 INT)", "OK:0");
        t("CREATE TABLE rm (id INT PRIMARY KEY, b1 INT, b2 INT, b3 INT, b4 INT, b5 INT, b6 INT)", "OK:0");
        t("CREATE TABLE rs (id INT PRIMARY KEY, c1 INT, c2 INT, c3 INT, c4 INT, c5 INT, c6 INT)", "OK:0");
        t("BEGIN", "OK:0");
        for (int i = 0; i < 400; i++) { snprintf(q, sizeof(q), "INSERT INTO rb (id, a1) VALUES (%d, %d)", i, i); t(q, "OK:1"); }
        for (int i = 0; i < 40; i++) { snprintf(q, sizeof(q), "INSERT INTO rm (id, b1) VALUES (%d, %d)", i, i); t(q, "OK:1"); }
        t("INSERT INTO rs (id, c1) VALUES (1, 7), (2, 8)", "OK:2");
        t("COMMIT", "OK:0");
        t("ANALYZE TABLE rb, rm, rs", "#3");
        t("SELECT * FROM rb JOIN rm ON rm.b1 = rb.a1 JOIN rs ON rs.c1 = rm.b1 WHERE rs.id = 1",
          "7|7|NULL|NULL|NULL|NULL|NULL|7|7|NULL|NULL|NULL|NULL|NULL|1|7|NULL|NULL|NULL|NULL|NULL");
        {   // P3.12 #7: con 128+ congiunti il riordino si saltava (risultato giusto, piano peggiore): ora rs resta prima
            static char big[20000];
            int k = snprintf(big, sizeof(big), "EXPLAIN SELECT COUNT(*) FROM rb JOIN rm ON rm.b1 = rb.a1 JOIN rs ON rs.c1 = rm.b1 WHERE rs.id = 1");
            for (int i = 0; i < 150; i++) k += snprintf(big + k, sizeof(big) - (size_t)k, " AND rb.id > %d", -1 - i);
            tests++;
            QueryResult* r = db_execute(big);
            char got[8192] = "";
            if (r && r->success) render(r, got, sizeof(got));
            if (strncmp(got, "1|Index lookup|rs ", 18)) { failed++; printf("FAIL %d: join reorder with 150 conjuncts\n   got: %.200s\n", tests, got); }
            db_result_free(r);
            memset(big, ' ', 7);                     // "EXPLAIN" -> spazi: la stessa query eseguita
            t(big, "1");
        }
        t("DROP TABLE rb", "OK:0"); t("DROP TABLE rm", "OK:0"); t("DROP TABLE rs", "OK:0");
    }
    {   // P4.2 (a): funzioni spaziali, valori nel formato interno di MySQL (SRID + WKB)
        t("SELECT HEX(POINT(1,2))", "000000000101000000000000000000F03F0000000000000040");
        t("SELECT ST_AsText(POINT(1.5,-2))", "POINT(1.5 -2)");
        t("SELECT ST_AsText(ST_GeomFromText('linestring( 0 0 , 1 1,2 0.5)'))", "LINESTRING(0 0,1 1,2 0.5)");
        t("SELECT ST_AsText(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,4 2,4 4,2 2))'))",
          "POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,4 2,4 4,2 2))");
        t("SELECT ST_AsText(ST_GeomFromText('MULTIPOINT(1 1, (2 2))'))", "MULTIPOINT((1 1),(2 2))");
        t("SELECT ST_AsText(ST_GeomFromText('GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(0 0,1 1))'))",
          "GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(0 0,1 1))");
        t("SELECT ST_AsText(ST_GeomFromText('GEOMETRYCOLLECTION EMPTY'))", "GEOMETRYCOLLECTION EMPTY");
        t("SELECT ST_GeometryType(ST_GeomFromText('MULTIPOLYGON(((0 0,1 0,1 1,0 0)))'))", "MULTIPOLYGON");
        t("SELECT ST_X(POINT(3,4)), ST_Y(POINT(3,4)), ST_SRID(POINT(3,4))", "3|4|0");
        t("SELECT ST_SRID(ST_GeomFromText('POINT(45 9)', 4326))", "4326");
        // SRID 4326: WKT in ordine lat lon; dentro x = longitudine
        t("SELECT ST_X(ST_GeomFromText('POINT(45 9)', 4326)), ST_Longitude(ST_GeomFromText('POINT(45 9)', 4326))", "45|9");
        t("SELECT ST_AsText(ST_GeomFromText('POINT(45 9)', 4326))", "POINT(45 9)");
        t("SELECT ST_AsGeoJSON(ST_GeomFromText('POINT(45 9)', 4326))", "{\"type\": \"Point\", \"coordinates\": [9.0, 45.0]}");
        t("SELECT ST_GeomFromText('POINT(95 9)', 4326)", "ERR:Latitude 95.000000 is out of range");
        t("SELECT ST_AsGeoJSON(ST_GeomFromText('LINESTRING(0 0,1.23456 2)'), 2)",
          "{\"type\": \"LineString\", \"coordinates\": [[0.0, 0.0], [1.23, 2.0]]}");
        t("SELECT ST_AsText(ST_GeomFromWKB(ST_AsBinary(POINT(7,8))))", "POINT(7 8)");
        t("SELECT ST_Distance(POINT(0,0), POINT(3,4))", "5");
        t("SELECT ST_Distance(POINT(5,5), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))", "0");
        t("SELECT ST_Distance(POINT(0,13), ST_GeomFromText('LINESTRING(-5 10,5 10)'))", "3");
        t("SELECT ROUND(ST_Distance_Sphere(POINT(12.4964,41.9028), POINT(9.19,45.4642)))", "476884");
        t("SELECT ROUND(ST_Distance(ST_GeomFromText('POINT(0 0)', 4326), ST_GeomFromText('POINT(1 0)', 4326)))", "110574");
        t("SELECT ST_Distance(POINT(0,0), ST_GeomFromText('POINT(0 0)', 4326))", "ERR:different srids");
        t("SELECT MBRContains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'), POINT(5,5)), "
          "MBRWithin(POINT(5,5), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))')), "
          "MBRIntersects(POINT(20,20), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))')), "
          "MBRDisjoint(POINT(20,20), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))", "1|1|0|1");
        t("SELECT ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,4 2,4 4,2 4,2 2))'), POINT(3,3)), "
          "ST_Contains(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,4 2,4 4,2 4,2 2))'), POINT(6,6)), "
          "ST_Within(POINT(10,5), ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0))'))", "0|1|0");
        t("SELECT ST_Area(ST_GeomFromText('POLYGON((0 0,10 0,10 10,0 10,0 0),(2 2,4 2,4 4,2 4,2 2))')), "
          "ST_Length(ST_GeomFromText('LINESTRING(0 0,3 4,3 10)'))", "96|11");
        t("SELECT ST_GeomFromText('POINT(1)')", "ERR:Invalid GIS data provided to function st_geomfromtext.");
        t("SELECT ST_GeomFromText('POLYGON((0 0,1 0,1 1,0 0.5))')", "ERR:Invalid GIS data");
        t("SELECT ST_PointFromText('LINESTRING(0 0,1 1)')", "ERR:Invalid GIS data");
        t("SELECT ST_AsText('abc')", "ERR:Invalid GIS data provided to function st_astext.");
        t("SELECT ST_AsText(NULL), ST_X(NULL)", "NULL|NULL");
        t("CREATE TABLE gpl (id INT PRIMARY KEY, g GEOMETRY NOT NULL SRID 0, p POINT)", "OK:0");
        t("INSERT INTO gpl VALUES (1, ST_GeomFromText('POLYGON((0 0,4 0,4 4,0 4,0 0))'), POINT(1,1)), "
          "(2, ST_GeomFromText('POINT(9 9)'), POINT(2,0))", "OK:2");
        t("SELECT id, ST_AsText(p), ST_Area(g) FROM gpl WHERE ST_Contains(g, POINT(2,2)) ORDER BY id", "1|POINT(1 1)|16");
        t("SELECT id FROM gpl ORDER BY ST_Distance(p, POINT(2,1)), id", "1;2");
        t("SELECT HEX(p) FROM gpl WHERE id = 2", "00000000010100000000000000000000400000000000000000");
        t("DROP TABLE gpl", "OK:0");
    }
    {   // P4.2 (b): indice SPATIAL (R-tree in memoria): stessi risultati della tabella senza indice, mantenuto dalle scritture
        static char q[600];
        t("CREATE TABLE spx (id INT PRIMARY KEY, g GEOMETRY NOT NULL SRID 0, SPATIAL KEY sg (g))", "OK:0");
        t("CREATE TABLE spy (id INT PRIMARY KEY, g GEOMETRY NOT NULL SRID 0)", "OK:0");
        t("BEGIN", "OK:0");
        for (int i = 0; i < 900; i++) {
            snprintf(q, sizeof(q), "INSERT INTO spx VALUES (%d, POINT(%d, %d))", i, i % 30, i / 30);
            t(q, "OK:1");
        }
        t("INSERT INTO spx VALUES (1000, ST_GeomFromText('POLYGON((3 3,8 3,8 9,3 9,3 3))')), "
          "(1001, ST_GeomFromText('LINESTRING(-5 -5,40 40)')), (1002, ST_GeomFromText('GEOMETRYCOLLECTION EMPTY'))", "OK:3");
        t("COMMIT", "OK:0");
        t("INSERT INTO spy SELECT * FROM spx", "OK:903");
        static const char* const pr[] = {
            "MBRContains(ST_GeomFromText('POLYGON((2 2,5 2,5 5,2 5,2 2))'), g)",
            "MBRIntersects(g, ST_GeomFromText('POLYGON((2.5 2.5,5 2.5,5 7,2.5 7,2.5 2.5))'))",
            "MBRWithin(g, ST_GeomFromText('LINESTRING(0 0,3 1)'))",
            "MBRTouches(g, ST_GeomFromText('POLYGON((8 9,12 9,12 12,8 12,8 9))'))",
            "MBREquals(g, POINT(7, 7))",
            "ST_Contains(ST_GeomFromText('POLYGON((0 0,6 0,6 6,0 0))'), g)",
            "ST_Intersects(POINT(4, 4), g)",
            "ST_Within(g, ST_GeomFromText('POLYGON((10 10,20 10,20 20,10 20,10 10))'))",
            "MBRContains(g, POINT(5, 5)) AND id > 10",
            "MBRIntersects(g, POINT(500, 500))",
        };
        int npr = (int)(sizeof(pr) / sizeof(pr[0]));
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < npr; i++) {
                char a[4096] = "", b[4096] = "";
                snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(id) FROM spx WHERE %s", pr[i]);
                QueryResult* r = db_execute(q);
                if (r && r->success) render(r, a, sizeof(a)); else snprintf(a, sizeof(a), "ERR");
                db_result_free(r);
                snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(id) FROM spy WHERE %s", pr[i]);
                r = db_execute(q);
                if (r && r->success) render(r, b, sizeof(b)); else snprintf(b, sizeof(b), "ERR");
                db_result_free(r);
                tests++;
                if (strcmp(a, b) || !strcmp(a, "ERR")) { failed++; printf("FAIL %d: spatial index round %d: %s\n   index: %s\n   scan:  %s\n", tests, round, pr[i], a, b); }
            }
            if (round == 0) {                     // scritture: l'indice segue inserimenti, modifiche e cancellazioni
                const char* w[] = { "UPDATE %s SET g = POINT(4, 4) WHERE id < 20", "DELETE FROM %s WHERE id BETWEEN 100 AND 160",
                                    "INSERT INTO %s VALUES (2000, ST_GeomFromText('POLYGON((1 1,2 1,2 2,1 1))'))",
                                    "UPDATE %s SET g = ST_GeomFromText('POINT(300 300)') WHERE id = 1000" };
                for (int k = 0; k < 4; k++) {
                    snprintf(q, sizeof(q), w[k], "spx"); db_result_free(db_execute(q));
                    snprintf(q, sizeof(q), w[k], "spy"); db_result_free(db_execute(q));
                }
            } else if (round == 1) {              // annullate: l'indice torna come prima
                t("BEGIN", "OK:0");
                t("DELETE FROM spx WHERE id < 500", "OK:439");
                t("UPDATE spx SET g = POINT(5, 5)", "OK:404");
                t("ROLLBACK", "OK:0");
            }
        }
        {
            tests++;
            QueryResult* r = db_execute("EXPLAIN SELECT id FROM spx WHERE MBRContains(ST_GeomFromText('POLYGON((2 2,5 2,5 5,2 5,2 2))'), g)");
            char got[8192] = "";
            if (r && r->success) render(r, got, sizeof(got));
            if (strncmp(got, "1|Spatial index scan|spx using spx.g (in-memory R-tree: ", 56)) { failed++; printf("FAIL %d: spatial EXPLAIN\n   got: %.300s\n", tests, got); }
            db_result_free(r);
        }
        t("SELECT COUNT(*) FROM spx WHERE MBRContains(g, NULL)", "0");
        t("SELECT COUNT(*) FROM spx WHERE MBRIntersects(g, ST_GeomFromText('POINT(1 1)', 4326))", "ERR:different srids");
        t("SELECT COUNT(*) FROM spx WHERE MBRIntersects(g, 'abc')", "ERR:Invalid GIS data");
        t("CREATE SPATIAL INDEX sy ON spy (g)", "OK:0");
        t("SELECT id FROM spy WHERE MBREquals(g, POINT(7, 7)) ORDER BY id", "217");
        t("DROP TABLE spx", "OK:0");
        t("DROP TABLE spy", "OK:0");
    }
    {   // P4.3: indice FULLTEXT (indice invertito in memoria): stesse righe e stessa rilevanza della tabella senza indice
        static char q[600];
        static const char* const wd[] = { "alpha", "Beta", "gamma", "delta", "omega", "database", "the", "ab", "CITTÀ", "xyz_1", "alphabet", "datum" };
        t("CREATE TABLE ftx (id INT PRIMARY KEY, a VARCHAR(80), b TEXT, FULLTEXT KEY fk (b, a))", "OK:0");
        t("CREATE TABLE fty (id INT PRIMARY KEY, a VARCHAR(80), b TEXT)", "OK:0");
        t("BEGIN", "OK:0");
        for (int i = 0; i < 600; i++) {
            if (i % 37 == 0) snprintf(q, sizeof(q), "INSERT INTO ftx VALUES (%d, '%s', NULL)", i, wd[i % 12]);
            else snprintf(q, sizeof(q), "INSERT INTO ftx VALUES (%d, '%s-%s', '%s, %s %s.')", i, wd[i % 12], wd[i % 5], wd[i % 7], wd[(i / 7) % 12], wd[i % 11]);
            t(q, "OK:1");
        }
        t("COMMIT", "OK:0");
        t("INSERT INTO fty SELECT * FROM ftx", "OK:600");
        static const char* const fm[] = {
            "MATCH(b, a) AGAINST('omega')", "MATCH(a, b) AGAINST('gamma delta')", "MATCH(b, a) AGAINST('città')",
            "MATCH(b, a) AGAINST('the ab')", "MATCH(b, a) AGAINST('nothing')", "MATCH(b, a) AGAINST(NULL)",
            "MATCH(b, a) AGAINST('+alpha -beta' IN BOOLEAN MODE)", "MATCH(b, a) AGAINST('+database +omega' IN BOOLEAN MODE)",
            "MATCH(b, a) AGAINST('alpha*' IN BOOLEAN MODE)", "MATCH(b, a) AGAINST('dat* -gamma' IN BOOLEAN MODE)",
            "MATCH(b, a) AGAINST('\"beta delta\"' IN BOOLEAN MODE)", "MATCH(b, a) AGAINST('+\"gamma omega\" xyz_1' IN BOOLEAN MODE)",
            "MATCH(b, a) AGAINST('-omega' IN BOOLEAN MODE)", "MATCH(b, a) AGAINST('database') AND id > 300",
        };
        int nfm = (int)(sizeof(fm) / sizeof(fm[0]));
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < nfm; i++) {
                char a[4096] = "", b[4096] = "";
                const char* tb[2] = { "ftx", "fty" };
                char* out[2] = { a, b };
                for (int k = 0; k < 2; k++) {
                    char m[300];
                    snprintf(m, sizeof(m), "%s", fm[i]);
                    char* cut = strstr(m, " AND ");
                    if (cut) *cut = '\0';
                    snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(id), ROUND(SUM(%s), 6) FROM %s WHERE %s", m, tb[k], fm[i]);
                    QueryResult* r = db_execute(q);
                    if (r && r->success) render(r, out[k], 4096); else snprintf(out[k], 4096, "ERR");
                    db_result_free(r);
                }
                tests++;
                if (strcmp(a, b) || !strcmp(a, "ERR")) { failed++; printf("FAIL %d: fulltext index round %d: %s\n   index: %s\n   scan:  %s\n", tests, round, fm[i], a, b); }
            }
            if (round == 0) {                     // scritture: l'indice segue inserimenti, modifiche e cancellazioni
                const char* w[] = { "UPDATE %s SET b = 'omega omega database' WHERE id < 40", "DELETE FROM %s WHERE id BETWEEN 100 AND 160",
                                    "INSERT INTO %s VALUES (2000, 'nuovo', 'gamma delta CITTÀ')", "UPDATE %s SET a = 'alphabetic' WHERE id %% 9 = 0",
                                    "UPDATE %s SET b = NULL WHERE id = 200" };
                for (int k = 0; k < 5; k++) {
                    snprintf(q, sizeof(q), w[k], "ftx"); db_result_free(db_execute(q));
                    snprintf(q, sizeof(q), w[k], "fty"); db_result_free(db_execute(q));
                }
            } else if (round == 1) {              // annullate: l'indice torna come prima
                t("BEGIN", "OK:0");
                t("DELETE FROM ftx WHERE id < 300", "OK:239");
                t("UPDATE ftx SET b = 'omega'", "OK:301");
                t("ROLLBACK", "OK:0");
            }
        }
        {
            tests++;
            QueryResult* r = db_execute("EXPLAIN SELECT id FROM ftx WHERE MATCH(b, a) AGAINST('nuovo')");
            char got[8192] = "";
            if (r && r->success) render(r, got, sizeof(got));
            if (strncmp(got, "1|Full-text index scan|ftx using ftx.b (in-memory inverted index: ", 66)) { failed++; printf("FAIL %d: fulltext EXPLAIN\n   got: %.300s\n", tests, got); }
            db_result_free(r);
        }
        t("DROP TABLE ftx", "OK:0");
        t("DROP TABLE fty", "OK:0");
    }
    {   // P3.12: più di 8 JOIN (WordPress meta_query, EAV di Magento); 61 tabelle come MySQL, la 62ª è un errore
        static char q[20000];
        t("CREATE TABLE jm (id INT PRIMARY KEY, k INT, v INT)", "OK:0");
        t("INSERT INTO jm VALUES (1, 1, 10), (2, 1, 20), (3, 2, 30)", "OK:3");
        int k = snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(t0.v) FROM jm t0");
        for (int i = 1; i < 12; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, " JOIN jm t%d ON t%d.id = t0.id", i, i);
        t(q, "3|60");
        k = snprintf(q, sizeof(q), "SELECT t60.v FROM jm t0");
        for (int i = 1; i < 61; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, " LEFT JOIN jm t%d ON t%d.id = t%d.id", i, i, i - 1);
        snprintf(q + k, sizeof(q) - (size_t)k, " WHERE t0.id = 3");
        t(q, "30");
        k = snprintf(q, sizeof(q), "SELECT 1 FROM jm t0");
        for (int i = 1; i < 62; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, " JOIN jm t%d ON 1", i);
        t(q, "ERR:Too many JOINs (max 60)");
        t("DROP TABLE jm", "OK:0");
    }
    {   // P3.12: 300 colonne aggiornate in un solo UPDATE / upsert (il tetto era 64 con 1024 colonne per tabella)
        static char q[60000];
        int k = snprintf(q, sizeof(q), "CREATE TABLE wide300 (id INT PRIMARY KEY");
        for (int c = 1; c < 300; c++) k += snprintf(q + k, sizeof(q) - (size_t)k, ", c%d INT", c);
        snprintf(q + k, sizeof(q) - (size_t)k, ")");
        t(q, "OK:0");
        t("INSERT INTO wide300 (id) VALUES (1)", "OK:1");
        k = snprintf(q, sizeof(q), "UPDATE wide300 SET ");
        for (int c = 1; c < 300; c++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sc%d = %d", c > 1 ? ", " : "", c, c);
        snprintf(q + k, sizeof(q) - (size_t)k, " WHERE id = 1");
        t(q, "OK:1");
        t("SELECT c1, c64, c65, c299 FROM wide300", "1|64|65|299");
        k = snprintf(q, sizeof(q), "INSERT INTO wide300 (id) VALUES (1) ON DUPLICATE KEY UPDATE ");
        for (int c = 1; c < 300; c++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sc%d = c%d + 1", c > 1 ? ", " : "", c, c);
        t(q, "OK:2");
        t("SELECT c1, c65, c299 FROM wide300", "2|66|300");
        k = snprintf(q, sizeof(q), "INSERT INTO wide300 (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET ");
        for (int c = 1; c < 300; c++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sc%d = 0", c > 1 ? ", " : "", c);
        t(q, "OK:2");
        t("SELECT c1 + c150 + c299 FROM wide300", "0");
        k = snprintf(q, sizeof(q), "UPDATE wide300 w JOIN wide300 v ON v.id = w.id SET ");   // multi-tabella: testi delle espressioni
        for (int c = 1; c < 300; c++) k += snprintf(q + k, sizeof(q) - (size_t)k, "%sw.c%d = %d", c > 1 ? ", " : "", c, 7);
        t(q, "OK:1");
        t("SELECT c1, c299 FROM wide300", "7|7");
        t("DROP TABLE wide300", "OK:0");
    }
    {   // P3.11: WITH RECURSIVE con più di 64 SELECT nell'unione (i passi dopo il 64° erano ignorati senza errore)
        static char q[8192];
        int k = snprintf(q, sizeof(q), "WITH RECURSIVE r(n) AS (SELECT 1");
        for (int i = 2; i <= 70; i++) k += snprintf(q + k, sizeof(q) - (size_t)k, " UNION ALL SELECT %d", i);
        k += snprintf(q + k, sizeof(q) - (size_t)k, " UNION ALL SELECT n + 1000 FROM r WHERE n < 70) SELECT COUNT(*), MAX(n) FROM r");
        t(q, "139|1069");                     // 70 SELECT fissi + 69 passi (1001..1069)
    }
    {   // P3.9: 100 000 parentesi annidate in una REGEXP facevano traboccare lo stack (il server cadeva)
        static char deep[200100];
        int k = snprintf(deep, sizeof(deep), "SELECT 'a' REGEXP '");
        for (int i = 0; i < 100000; i++) deep[k++] = '(';
        deep[k++] = 'a';
        for (int i = 0; i < 100000; i++) deep[k++] = ')';
        snprintf(deep + k, sizeof(deep) - (size_t)k, "'");
        t(deep, "ERR:nested parentheses");
        t("SELECT 'abc' REGEXP '((((a))))b', REGEXP_REPLACE('aXbXc', '(X)', '-')", "1|a-b-c");
        // backtracking esponenziale: prima "nessuna corrispondenza" dopo 2 milioni di passi PER RIGA (38 s su 2 000
        // righe con il motore bloccato); ora errore alla prima riga, come ER_REGEXP_TIME_OUT di MySQL
        t("CREATE TABLE rxd (s VARCHAR(40))", "OK:0");
        {
            char ins[60000];
            int ki = snprintf(ins, sizeof(ins), "INSERT INTO rxd VALUES ");
            for (int i = 0; i < 1000; i++) ki += snprintf(ins + ki, sizeof(ins) - (size_t)ki, "%s('aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa')", i ? "," : "");
            t(ins, "OK:1000");
        }
        double rx0 = now_ms_sql();
        t("SELECT COUNT(*) FROM rxd WHERE s REGEXP '(a*)*b'", "ERR:Regular expression too expensive");
        CHECK_SQL(now_ms_sql() - rx0 < 2000, "pathological REGEXP stops at the first row (%.0f ms)", now_ms_sql() - rx0);
        t("SELECT COUNT(*) FROM rxd WHERE s REGEXP 'a+$'", "1000");          // dopo l'errore le scansioni ripartono
        t("DROP TABLE rxd", "OK:0");
        {
            pthread_attr_t at;
            pthread_t th;
            pthread_attr_init(&at);
            pthread_attr_setstacksize(&at, 1u << 20);
            bool started = pthread_create(&th, &at, rx_small_stack, NULL) == 0;
            if (started) pthread_join(th, NULL);
            CHECK_SQL(started && g_rx1m == 1, "deep regex with captures on a 1 MB stack stops at the limit (%d)", g_rx1m);
        }
        {   // P3.9: chiavi oltre 255 byte e percorsi oltre 1 024 (prima: NULL, errore, documento invariato, percorso troncato)
            static char q[32768], doc[8192], path[4096], k300[301];
            memset(k300, 'k', 300); k300[300] = '\0';
            snprintf(q, sizeof(q), "SELECT JSON_EXTRACT('{\"%s\": 42}', '$.%s')", k300, k300);
            t(q, "42");
            snprintf(q, sizeof(q), "SELECT JSON_SET('{\"%s\": 1}', '$.%s', 2) = '{\"%s\": 2}'", k300, k300, k300);
            t(q, "1");
            int kd = 0, kp = snprintf(path, sizeof(path), "$");
            for (int i = 0; i < 12; i++) {
                char key[110];
                snprintf(key, sizeof(key), "a%03d%096d", i, 0);
                kd += snprintf(doc + kd, sizeof(doc) - (size_t)kd, "{\"%s\": ", key);
                kp += snprintf(path + kp, sizeof(path) - (size_t)kp, ".%s", key);
            }
            kd += snprintf(doc + kd, sizeof(doc) - (size_t)kd, "{\"t\": \"1\"}");
            for (int i = 0; i < 12; i++) kd += snprintf(doc + kd, sizeof(doc) - (size_t)kd, "}");
            snprintf(q, sizeof(q), "SELECT JSON_UNQUOTE(JSON_EXTRACT(JSON_SET('%s', '%s.t', 'five'), '%s.t'))", doc, path, path);
            t(q, "five");
            snprintf(q, sizeof(q), "SELECT JSON_SEARCH('%s', 'one', '1') = JSON_QUOTE('%s.t')", doc, path);
            t(q, "1");
        }
        // JSON_SEARCH: il LIKE era ricorsivo per carattere (stack) ed esponenziale con più %
        int k2 = snprintf(deep, sizeof(deep), "SELECT JSON_SEARCH('[\"");
        for (int i = 0; i < 90000; i++) deep[k2++] = 'a';
        k2 += snprintf(deep + k2, sizeof(deep) - (size_t)k2, "\"]', 'one', '");
        for (int i = 0; i < 90000; i++) deep[k2++] = '_';
        snprintf(deep + k2, sizeof(deep) - (size_t)k2, "')");
        t(deep, "\"$[0]\"");
        t("SELECT JSON_SEARCH('[\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"]', 'one', '%a%a%a%a%a%a%a%a%a%a%a%a%a%b'), "
          "JSON_SEARCH('[\"x_y\", \"xzy\"]', 'all', 'x\\\\_y'), JSON_SEARCH('[\"abc\"]', 'one', '%b%')", "NULL|\"$[0]\"|\"$[0]\"");
        // LIKE dell'executor: stessi due problemi (ricorsione per ogni %, tempo esponenziale)
        t("SELECT 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' LIKE '%a%a%a%a%a%a%a%a%a%a%a%a%a%b', 'abcabc' LIKE '%b_a%c', "
          "'100%' LIKE '100!%' ESCAPE '!', '1000' LIKE '100!%' ESCAPE '!', 'AbC' LIKE 'a%c', 'abc' LIKE 'ab', '' LIKE '%', 'x' LIKE ''",
          "0|1|1|0|1|0|1|0");
        k2 = snprintf(deep, sizeof(deep), "SELECT 'zzz' LIKE '");
        for (int i = 0; i < 60000; i++) { deep[k2++] = '%'; deep[k2++] = 'z'; }
        snprintf(deep + k2, sizeof(deep) - (size_t)k2, "'");
        t(deep, "0");
    }
    {   // P1.14: join in pipeline verso gli aggregati e il LIMIT. Prima ogni join costruiva tutte le combinazioni (al
        // massimo 10 milioni: "The JOIN produces too many rows") anche per contarle o per prenderne 3
        t("CREATE TABLE jx1 (id INT PRIMARY KEY, g INT, v INT)", "OK:0");
        t("CREATE TABLE jx2 (id INT PRIMARY KEY, g INT, w INT)", "OK:0");
        for (int tb = 1; tb <= 2; tb++) {
            static char ins[200000];
            for (int i0 = 0; i0 < 4600; i0 += 1150) {
                int k2 = snprintf(ins, sizeof(ins), "INSERT INTO jx%d VALUES ", tb);
                for (int i = i0; i < i0 + 1150; i++) k2 += snprintf(ins + k2, sizeof(ins) - (size_t)k2, "%s(%d,%d,%d)", i > i0 ? "," : "", i, i % 2, tb == 1 ? i : i % 10);
                t(ins, "OK:1150");
            }
        }
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.g = jx1.g", "10580000");               // 2 x 2300 x 2300
        t("SELECT jx1.g, COUNT(*), SUM(jx2.w), MIN(jx1.v), MAX(jx2.id) FROM jx1 JOIN jx2 ON jx2.g = jx1.g GROUP BY jx1.g ORDER BY 1",
          "0|5290000|21160000|0|4598;1|5290000|26450000|1|4599");
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.g = jx1.g WHERE jx1.v % 10 = jx2.w", "2116000");   // condizione fra le due
        t("SELECT jx1.g, COUNT(*) FROM jx1 JOIN jx2 ON jx2.g = jx1.g GROUP BY jx1.g HAVING SUM(jx2.w) > 25000000", "1|5290000");
        t("SELECT jx1.id, jx2.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g LIMIT 3", "0|0;0|2;0|4");
        t("SELECT jx1.id, jx2.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g WHERE jx2.w > jx1.v LIMIT 2 OFFSET 1", "0|4;0|6");
        t("SELECT COUNT(*) FROM (SELECT jx1.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g LIMIT 7) q", "7");
        t("SELECT EXISTS (SELECT 1 FROM jx1 JOIN jx2 ON jx2.g = jx1.g WHERE jx2.w = 9)", "1");
        t("SELECT COUNT(*), COUNT(jx1.id) FROM jx1 RIGHT JOIN jx2 ON jx2.id = jx1.id + 4000", "4600|600");
        t("SELECT COUNT(*), COUNT(jx2.id) FROM jx1 LEFT JOIN jx2 ON jx2.id = jx1.id + 4000 WHERE jx1.id < 1000", "1000|600");
        t("SELECT COUNT(*) FROM jx1 a JOIN jx2 b ON b.id = a.id JOIN jx1 c ON c.g = b.g WHERE a.id < 10", "23000");   // tre tabelle
        t("SELECT jx1.g, COUNT(*) FROM jx1 FULL JOIN jx2 ON jx2.id = jx1.id + 4500 GROUP BY jx1.g ORDER BY 1", "NULL|4500;0|2300;1|2300");
        // R2: hash sull'espressione delle sorgenti precedenti; NULL non trova righe, un valore non intero le prova tutte
        t("SELECT COUNT(*), COUNT(jx2.id) FROM jx1 LEFT JOIN jx2 ON jx2.id = jx1.id + NULL WHERE jx1.id < 5", "5|0");
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.id = jx1.id * 1.0 WHERE jx1.id < 100", "100");
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.id = jx1.id / 2 WHERE jx1.id < 100", "50");
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.id = jx1.id + 0.5 WHERE jx1.id < 100", "0");
        t("SELECT COUNT(*) FROM jx1 JOIN jx2 ON jx2.id = -jx1.id + 10 WHERE jx1.id < 100", "11");
        {
            tests++;
            QueryResult* r = db_execute("EXPLAIN SELECT COUNT(*) FROM jx1 RIGHT JOIN jx2 ON jx2.id = jx1.id + 4000");
            char got[4096];
            if (r && r->success) render(r, got, sizeof(got)); else snprintf(got, sizeof(got), "ERR");
            if (!strstr(got, "Hash join|RIGHT JOIN jx2")) { failed++; printf("FAIL %d: EXPLAIN hash su espressione\n   got: %s\n", tests, got); }
            db_result_free(r);
        }
        // ORDER BY ... LIMIT sul join: le migliori combinazioni durante il join (TopSink), non tutte e 10,58 milioni
        t("SELECT jx1.id, jx2.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g ORDER BY jx2.w DESC, jx1.id DESC LIMIT 3", "4599|9;4599|19;4599|29");
        t("SELECT jx1.id, jx2.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g WHERE jx1.v % 10 = jx2.w ORDER BY jx1.v + jx2.id LIMIT 2", "0|0;1|1");
        t("SELECT jx1.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g ORDER BY jx1.v DESC LIMIT 2 OFFSET 2299", "4599;4598");
        // GROUP BY senza aggregati (WordPress: GROUP BY wp_posts.ID su un join): una combinazione per gruppo nel pozzo
        t("SELECT jx1.g, jx2.w FROM jx1 JOIN jx2 ON jx2.g = jx1.g GROUP BY jx1.g, jx2.w ORDER BY 1, 2", "0|0;0|2;0|4;0|6;0|8;1|1;1|3;1|5;1|7;1|9");
        t("SELECT jx1.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g GROUP BY jx1.id ORDER BY jx1.id DESC LIMIT 2", "4599;4598");
        // SELECT DISTINCT sul join: una combinazione per riga d'output; con LIMIT senza ORDER BY si ferma prima
        t("SELECT DISTINCT jx1.g, jx2.w FROM jx1 JOIN jx2 ON jx2.g = jx1.g ORDER BY 1, 2", "0|0;0|2;0|4;0|6;0|8;1|1;1|3;1|5;1|7;1|9");
        t("SELECT DISTINCT jx2.w FROM jx1 JOIN jx2 ON jx2.g = jx1.g LIMIT 3", "0;2;4");
        t("SELECT COUNT(*) FROM (SELECT DISTINCT jx1.id FROM jx1 JOIN jx2 ON jx2.g = jx1.g WHERE jx2.w = 3) q", "2300");
        t("DROP TABLE jx1", "OK:0");
        t("DROP TABLE jx2", "OK:0");
    }
    {   // P1.14: ORDER BY ... LIMIT senza indice: la lettura tiene solo le righe che possono entrare (TopGate), stesso
        // risultato e stesso spareggio (ordine di lettura) di quando teneva tutte le righe
        t("CREATE TABLE tn (id INT PRIMARY KEY, v INT, g INT, s VARCHAR(20))", "OK:0");
        static char ins[400000];
        for (int i0 = 0; i0 < 20000; i0 += 5000) {
            int k2 = snprintf(ins, sizeof(ins), "INSERT INTO tn VALUES ");
            for (int i = i0; i < i0 + 5000; i++) k2 += snprintf(ins + k2, sizeof(ins) - (size_t)k2, "%s(%d,%d,%d,'s%05d')", i > i0 ? "," : "", i, 19999 - i, i % 10, (i * 37) % 20000);
            t(ins, "OK:5000");
        }
        t("SELECT id, v FROM tn ORDER BY v LIMIT 3", "19999|0;19998|1;19997|2");      // ogni riga batte la precedente
        t("SELECT id FROM tn ORDER BY g, id DESC LIMIT 4 OFFSET 2", "19970;19960;19950;19940");
        t("SELECT id FROM tn ORDER BY g LIMIT 3", "0;10;20");                          // pareggi: ordine di lettura
        t("SELECT id FROM tn ORDER BY g DESC LIMIT 2", "9;19");
        t("SELECT id, v % 100 AS m FROM tn ORDER BY m, id LIMIT 2", "99|0;199|0");     // alias
        t("SELECT id FROM tn ORDER BY 1 DESC LIMIT 1", "19999");
        t("SELECT id FROM tn WHERE g = 3 ORDER BY s DESC LIMIT 2", "3243;13513");
        t("SELECT COUNT(*) FROM (SELECT id FROM tn ORDER BY s LIMIT 15000) q", "15000");
        t("SELECT COUNT(*) FROM (SELECT id, RAND() AS r FROM tn ORDER BY r LIMIT 1) q", "1");   // RAND: niente TopGate
        {   // EXPLAIN ANALYZE: la riga Filter conta le righe tenute (prima tutte quelle che passavano il filtro)
            QueryResult* r = db_execute("EXPLAIN ANALYZE SELECT id FROM tn WHERE g < 5 ORDER BY v LIMIT 3");
            char got[4096] = "";
            if (r && r->success) render(r, got, sizeof(got));
            const char* fr = strstr(got, "|Filter|");
            const char* end = fr ? strchr(fr, ';') : NULL;
            tests++;
            if (!fr || !end || end - fr < 2 || strncmp(end - 2, "|3", 2)) { failed++; printf("FAIL %d: top-N keeps 3 rows: %s\n", tests, got); }
            db_result_free(r);
        }
        // agg(DISTINCT ...) e GROUP_CONCAT durante la lettura (accumulatori): prima tutte le righe in memoria
        t("SELECT g, COUNT(DISTINCT id % 7), GROUP_CONCAT(id) FROM tn WHERE id < 25 GROUP BY g ORDER BY g LIMIT 3", "0|3|0,10,20;1|3|1,11,21;2|3|2,12,22");
        t("SELECT GROUP_CONCAT(DISTINCT g ORDER BY g DESC) FROM tn WHERE id < 30", "9,8,7,6,5,4,3,2,1,0");
        // GROUP_CONCAT ... ORDER BY con l'accumulatore: a parità l'ordine delle righe, NULL per primi in ASC, le due
        // strade (scansione che aggrega e righe del gruppo, forzata da HAVING con una sottoquery) uguali
        t("SELECT g, GROUP_CONCAT(id ORDER BY id % 3, id DESC) FROM tn WHERE id < 40 GROUP BY g ORDER BY g LIMIT 2",
          "0|30,0,10,20;1|21,31,1,11");
        t("SELECT g, GROUP_CONCAT(id ORDER BY id % 3, id DESC) FROM tn WHERE id < 40 GROUP BY g HAVING (SELECT 1) = 1 ORDER BY g LIMIT 2",
          "0|30,0,10,20;1|21,31,1,11");
        t("SELECT GROUP_CONCAT(id ORDER BY g) FROM tn WHERE id IN (5, 3, 12, 1, 15, 22)", "1,12,22,3,5,15");   // parità: righe in ordine
        t("SELECT GROUP_CONCAT(id ORDER BY NULLIF(id % 4, 0) DESC SEPARATOR '') FROM tn WHERE id < 9", "372615048");
        t("SELECT GROUP_CONCAT(id ORDER BY NULLIF(id % 4, 0) SEPARATOR '') FROM tn WHERE id < 9", "048152637");
        t("SELECT LENGTH(GROUP_CONCAT(s ORDER BY id DESC)) = LENGTH(GROUP_CONCAT(s)), "
          "LEFT(GROUP_CONCAT(id ORDER BY id DESC), 12) FROM tn", "1|19999,19998,");
        // oltre il limite di 1 MB: i pezzi che cadrebbero dopo il taglio si scartano già durante la lettura
        t("SELECT LENGTH(g), RIGHT(g, 16) FROM (SELECT GROUP_CONCAT(CONCAT(REPEAT('x', 50), id) ORDER BY id DESC) AS g FROM tn) q",
          "1048576|1117,xxxxxxxxxxx");
        t("SELECT RIGHT(GROUP_CONCAT(CONCAT(REPEAT('x', 50), id) ORDER BY id DESC), 16) FROM tn HAVING (SELECT 1) = 1",
          "1117,xxxxxxxxxxx");
        t("SELECT COUNT(DISTINCT g, id % 2), SUM(DISTINCT g), AVG(DISTINCT g) FROM tn", "10|45|4.5000");
        t("SELECT g, GROUP_CONCAT(DISTINCT id % 3 SEPARATOR '') FROM tn WHERE g < 2 GROUP BY g", "0|012;1|120");
        t("SELECT GROUP_CONCAT(s) FROM tn WHERE id < 0", "NULL");
        t("SELECT g FROM tn GROUP BY g HAVING g > 7", "8;9");                           // senza aggregati: una riga per gruppo
        // in HAVING l'alias della SELECT vale prima della colonna omonima (Connector/J getTables)
        t("SELECT id, CASE WHEN id = 1 THEN 9 ELSE 0 END AS id FROM tn WHERE id < 3 HAVING id = 9", "1|9");
        t("SELECT id FROM tn WHERE id < 5 HAVING id > 2 ORDER BY id", "3;4");          // senza GROUP BY né aggregati: per riga
        t("SELECT id FROM tn WHERE id < 0 HAVING id > 2", "");
        t("SELECT COUNT(*) FROM tn WHERE id < 0 HAVING COUNT(*) = 0", "0");
        t("SELECT g, s FROM tn WHERE id < 3 GROUP BY g, s ORDER BY g", "0|s00000;1|s00037;2|s00074");
        {   // ORDER BY alias / posizione di una colonna non pura: la colonna mostrata è quella ordinata (RAND() una volta
            // per riga, come MySQL; prima si ricalcolava per l'output: valori fuori ordine)
            const char* qs[] = { "SELECT id, RAND() AS r FROM tn ORDER BY r LIMIT 6", "SELECT id, RAND() FROM tn ORDER BY 2 DESC LIMIT 6",
                                 "SELECT DISTINCT g, RAND() AS r FROM tn WHERE id < 30 ORDER BY r", "SELECT id, UUID() AS u FROM tn WHERE id < 50 ORDER BY u" };
            for (int qi = 0; qi < 4; qi++) {
                QueryResult* r = db_execute(qs[qi]);
                tests++;
                bool ok = r && r->success && r->num_rows >= 6;
                for (int i = 1; ok && i < r->num_rows; i++) {
                    const char* a0 = r->rows[i - 1].cells[1].value;
                    const char* a1 = r->rows[i].cells[1].value;
                    int c = qi == 3 ? strcmp(a0, a1) : (atof(a0) < atof(a1) ? -1 : atof(a0) > atof(a1));
                    if (qi == 1 ? c < 0 : c > 0) ok = false;
                }
                if (!ok) { failed++; printf("FAIL %d: %s: the shown column is not the sorted one\n", tests, qs[qi]); }
                db_result_free(r);
            }
        }
        t("DROP TABLE tn", "OK:0");
    }
    {   // P1.14: la scansione copia solo i testi usati dopo i filtri di lettura; ogni altro uso deve vedere il valore
        t("CREATE TABLE pr1 (id INT PRIMARY KEY, a VARCHAR(10), b VARCHAR(10), c TEXT)", "OK:0");
        t("CREATE TABLE pr2 (id INT PRIMARY KEY, a VARCHAR(10), z VARCHAR(10))", "OK:0");
        t("INSERT INTO pr1 VALUES (1, 'x', 'p', 'c1'), (2, 'y', 'q', 'c2'), (3, 'x', 'r', 'c3')", "OK:3");
        t("INSERT INTO pr2 VALUES (10, 'x', 'z1'), (20, 'y', 'z2')", "OK:2");
        t("SELECT COUNT(*), SUM(id) FROM pr1 WHERE b <> 'zz' AND c LIKE 'c%'", "3|6");
        t("SELECT id FROM pr1 WHERE a = 'x' ORDER BY c DESC", "3;1");
        t("SELECT a, COUNT(*) FROM pr1 WHERE b <> 'q' GROUP BY a", "x|2");
        t("SELECT a FROM pr1 GROUP BY a HAVING MAX(c) = 'c3'", "x");
        t("SELECT id, (SELECT z FROM pr2 WHERE pr2.a = pr1.a) FROM pr1 WHERE c <> 'c2' ORDER BY id", "1|z1;3|z1");
        t("SELECT pr1.id, z FROM pr1 NATURAL JOIN pr2 ORDER BY pr1.id", "");
        t("SELECT pr1.id, z FROM pr1 JOIN pr2 USING (a) ORDER BY pr1.id", "1|z1;2|z2;3|z1");
        t("SELECT * FROM pr1 WHERE b = 'q'", "2|y|q|c2");
        t("SELECT id, ROW_NUMBER() OVER (PARTITION BY a ORDER BY b DESC) FROM pr1 ORDER BY id", "1|2;2|1;3|1");
        t("SELECT id FROM pr1 WHERE EXISTS (SELECT 1 FROM pr2 WHERE pr2.a = pr1.a AND pr1.b = 'q')", "2");
        t("SELECT id FROM pr1 LIMIT 2", "1;2");
        t("SELECT id, c FROM pr1 LIMIT 1 OFFSET 2", "3|c3");
        t("SELECT id FROM pr1 WHERE b > 'p' LIMIT 1", "2");
        t("SELECT DISTINCT a FROM pr1 LIMIT 1", "x");
        t("SELECT CONCAT(a, b) FROM pr1 WHERE c = 'c1'", "xp");
        t("DROP TABLE pr1", "OK:0");
        t("DROP TABLE pr2", "OK:0");
    }
    t("SELECT DATE_TRUNC('month', '2024-03-15 10:20:30'), DATE_TRUNC('week', '2024-03-15'), DATE_PART('quarter', '2024-08-01')", "2024-03-01 00:00:00|2024-03-11 00:00:00|3");
    t("SELECT MAKE_SET(5, 'a', 'b', 'c'), EXPORT_SET(5, 'Y', 'N', ',', 4)", "a,c|Y,N,Y,N");
    // ── RETURNING, ON CONFLICT, MERGE, ROLLUP / CUBE / GROUPING SETS, PREPARE / EXECUTE ──
    t("CREATE TABLE ut (id INT PRIMARY KEY AUTO_INCREMENT, nome VARCHAR(20) UNIQUE, n INT DEFAULT 0)", "OK:0");
    t("INSERT INTO ut (nome) VALUES ('a'), ('b') RETURNING id, nome, n * 10 AS dieci", "1|a|0;2|b|0");
    t("INSERT INTO ut (nome, n) VALUES ('a', 5) ON CONFLICT (nome) DO NOTHING", "OK:0");
    t("INSERT INTO ut (nome, n) VALUES ('a', 5) ON CONFLICT (nome) DO UPDATE SET n = ut.n + EXCLUDED.n", "OK:2");
    t("SELECT n FROM ut WHERE nome = 'a'", "5");
    t("INSERT INTO ut (nome, n) VALUES ('b', 7) ON CONFLICT (nome) DO UPDATE SET n = EXCLUDED.n WHERE ut.n > 100", "OK:2");
    t("SELECT n FROM ut WHERE nome = 'b'", "0");
    t("UPDATE ut SET n = n + 1 WHERE nome = 'b' RETURNING *", "2|b|1");
    t("DELETE FROM ut WHERE nome = 'b' RETURNING id, UPPER(nome)", "2|B");
    t("UPDATE ut SET n = 0 WHERE id = 99 RETURNING id", "#0");
    t("CREATE TABLE mag (cod VARCHAR(10) PRIMARY KEY, qta INT, nota VARCHAR(20))", "OK:0");
    t("INSERT INTO mag VALUES ('A', 10, NULL), ('B', 0, NULL), ('C', 5, NULL)", "OK:3");
    t("CREATE TABLE arrivi (cod VARCHAR(10), qta INT)", "OK:0");
    t("INSERT INTO arrivi VALUES ('A', 5), ('B', 0), ('D', 7)", "OK:3");
    t("MERGE INTO mag AS m USING arrivi AS a ON m.cod = a.cod WHEN MATCHED AND a.qta = 0 THEN DELETE "
      "WHEN MATCHED THEN UPDATE SET qta = m.qta + a.qta, nota = 'agg' WHEN NOT MATCHED THEN INSERT (cod, qta, nota) VALUES (a.cod, a.qta, 'nuovo')", "OK:3");
    t("SELECT cod, qta, nota FROM mag ORDER BY cod", "A|15|agg;C|5|NULL;D|7|nuovo");
    t("MERGE INTO mag USING (VALUES ('Z', 9)) AS v(cod, q) ON mag.cod = v.cod WHEN NOT MATCHED THEN INSERT VALUES (v.cod, v.q, 'l''ape')", "OK:1");
    t("SELECT nota FROM mag WHERE cod = 'Z'", "l'ape");
    t("CREATE TABLE vend (anno INT, reg VARCHAR(10), imp INT)", "OK:0");
    t("INSERT INTO vend VALUES (2023,'N',10),(2023,'S',20),(2024,'N',30),(2024,'S',40),(2024,'S',5)", "OK:5");
    t("SELECT anno, reg, SUM(imp) FROM vend GROUP BY anno, reg WITH ROLLUP", "2023|N|10;2023|S|20;2024|N|30;2024|S|45;2023|NULL|30;2024|NULL|75;NULL|NULL|105");
    // WITH ROLLUP seguito da UNION: i rami del ROLLUP restano (prima il ramo della UNION li sostituiva: righe dei totali
    // perse e memoria persa, trovato dal fuzzer)
    t("SELECT anno, SUM(imp) FROM vend GROUP BY anno WITH ROLLUP UNION ALL SELECT 1999, 0", "2023|30;2024|75;NULL|105;1999|0");
    t("SELECT anno, SUM(imp), GROUPING(anno) FROM vend GROUP BY ROLLUP(anno) ORDER BY anno", "NULL|105|1;2023|30|0;2024|75|0");
    t("SELECT anno, reg, COUNT(*) FROM vend GROUP BY CUBE(anno, reg) HAVING COUNT(*) > 2", "2024|NULL|3;NULL|S|3;NULL|NULL|5");
    t("SELECT anno, reg, SUM(imp) FROM vend GROUP BY GROUPING SETS ((anno), (reg), ())", "2023|NULL|30;2024|NULL|75;NULL|N|40;NULL|S|65;NULL|NULL|105");
    t("PREPARE ins FROM 'INSERT INTO vend VALUES (?, ?, ?)'", "OK:0");
    t("SET @a = 2025, @b = 'l''ape?', @c = 1", "OK:0");
    t("EXECUTE ins USING @a, @b, @c", "OK:1");
    t("SELECT reg FROM vend WHERE anno = 2025", "l'ape?");
    t("SET @q = 'SELECT COUNT(*) FROM vend WHERE anno > ?'", "OK:0");
    t("PREPARE conta FROM @q", "OK:0");
    t("SET @y = 2023", "OK:0");
    t("EXECUTE conta USING @y", "4");
    t("EXECUTE conta", "ERR:Incorrect arguments to EXECUTE");
    t("DEALLOCATE PREPARE conta", "OK:0");
    t("EXECUTE conta USING @y", "ERR:Unknown prepared statement");
    t("CREATE TABLE idt (id INT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, x INT)", "OK:0");
    t("CREATE TABLE idt2 (id INT IDENTITY(1, 1) PRIMARY KEY, x INT)", "OK:0");
    t("INSERT INTO idt (x) VALUES (5), (6) RETURNING id", "1;2");
    // colonne calcolate
    t("CREATE TABLE calc (id INT PRIMARY KEY, prezzo DECIMAL(8,2), qta INT, totale DECIMAL(10,2) GENERATED ALWAYS AS (prezzo * qta) STORED, "
      "nome VARCHAR(20), sigla VARCHAR(5) AS (UPPER(LEFT(nome, 3))))", "OK:0");
    t("INSERT INTO calc (id, prezzo, qta, nome) VALUES (1, 2.50, 4, 'penna'), (2, 10, NULL, 'zaino')", "OK:2");
    t("SELECT totale, sigla FROM calc ORDER BY id", "10.00|PEN;NULL|ZAI");
    t("INSERT INTO calc (id, prezzo, qta, totale) VALUES (3, 1, 1, 5)", "ERR:generated column 'totale'");
    t("UPDATE calc SET qta = 3 WHERE id = 2", "OK:1");
    t("SELECT totale FROM calc WHERE id = 2", "30.00");
    t("UPDATE calc SET totale = 1", "ERR:generated column 'totale'");
    t("SELECT GENERATION_EXPRESSION FROM information_schema.COLUMNS WHERE TABLE_NAME = 'calc' AND COLUMN_NAME = 'sigla'", "UPPER(LEFT(nome, 3))");
    t("ALTER TABLE calc ADD COLUMN iva DECIMAL(10,2) AS (totale * 0.22)", "OK:0");
    t("SELECT iva FROM calc ORDER BY id", "2.20;6.60");
    t("ALTER TABLE calc RENAME COLUMN qta TO quantita", "OK:0");
    t("UPDATE calc SET quantita = 10 WHERE id = 1", "OK:1");
    t("SELECT totale, iva FROM calc WHERE id = 1", "25.00|5.50");
    t("ALTER TABLE calc DROP COLUMN prezzo", "ERR:used by generated column 'totale'");
    t("CREATE TABLE calc2 (a INT, b INT AS (nonesiste + 1))", "ERR:Unknown column 'nonesiste'");
    // VIRTUAL (anche senza parola, come MySQL) e STORED riportati fedeli (MO2)
    t("CREATE TABLE calcv (a INT, v INT AS (a + 1), w INT GENERATED ALWAYS AS (a * 2) VIRTUAL, s INT AS (a - 1) STORED, p INT AS (a) PERSISTENT)", "OK:0");
    t("INSERT INTO calcv (a) VALUES (5)", "OK:1");
    t("SELECT v, w, s, p FROM calcv", "6|10|4|5");
    t("CREATE INDEX calcv_v ON calcv (v)", "OK:0");
    t("INSERT INTO calcv (a) VALUES (7), (9)", "OK:2");
    t("UPDATE calcv SET a = 1 WHERE a = 9", "OK:1");
    t("SELECT a FROM calcv WHERE v = 8", "7");
    t("SELECT a FROM calcv WHERE v = 10", "");
    t("SELECT a FROM calcv WHERE v = 2", "1");
    t("SELECT a FROM calcv WHERE a + 1 = 8", "7");                     // l'espressione trova l'indice della colonna
    t("EXPLAIN SELECT a FROM calcv WHERE a + 1 = 8", "1|Index lookup|calcv using calcv.v (in-memory index)|1;2|Filter|WHERE calcv.v = 8 (on calcv, before the joins)|1;3|Projection|a|1");
    t("EXPLAIN SELECT a FROM calcv WHERE a * 2 = 14", "1|Table scan|calcv (about 3 rows)|3;2|Filter|WHERE (a * 2) = 14 (on calcv, before the joins)|1;3|Projection|a|1");            // w senza indice: resta l'espressione
    t("DELETE FROM calcv WHERE a > 4", "OK:2");
    // MO3: indici sui percorsi JSON (-> e ->> restano attaccati nel testo salvato e si riparsano)
    t("CREATE TABLE jdoc (id INT PRIMARY KEY, doc JSON, nm VARCHAR(20) AS (doc->>'$.name'), INDEX (nm))", "OK:0");
    t("INSERT INTO jdoc (id, doc) VALUES (1, '{\"name\":\"ann\",\"age\":30}'), (2, '{\"name\":\"bob\",\"age\":40}'), (3, '{\"name\":\"cy\",\"age\":50}')", "OK:3");
    t("CREATE INDEX jdoc_age ON jdoc ((CAST(doc->>'$.age' AS UNSIGNED)))", "OK:0");
    t("EXPLAIN SELECT id FROM jdoc WHERE doc->>'$.name' = 'bob'", "1|Index lookup|jdoc using jdoc.nm (in-memory index)|1;2|Filter|WHERE jdoc.nm = 'bob' (on jdoc, before the joins)|1;3|Projection|id|1");
    t("EXPLAIN SELECT id FROM jdoc WHERE CAST(JSON_UNQUOTE(JSON_EXTRACT(doc, '$.age')) AS UNSIGNED) = 40",
      "1|Index lookup|jdoc using jdoc.!hidden!jdoc_age!0 (in-memory index)|1;2|Filter|WHERE jdoc.!hidden!jdoc_age!0 = 40 (on jdoc, before the joins)|1;3|Projection|id|1");
    t("UPDATE jdoc SET doc = JSON_SET(doc, '$.name', 'bo', '$.age', 45) WHERE id = 2", "OK:1");
    t("SELECT id FROM jdoc WHERE doc->>'$.name' = 'bob'", "");
    t("SELECT id, nm FROM jdoc WHERE doc->>'$.name' = 'bo'", "2|bo");
    t("SELECT id FROM jdoc WHERE CAST(doc->>'$.age' AS UNSIGNED) = 45", "2");
    t("SELECT id FROM jdoc WHERE CAST(doc->>'$.age' AS UNSIGNED) > 40 ORDER BY id", "2;3");
    t("CREATE VIEW jdoc_v AS SELECT id, doc->'$.age' AS age FROM jdoc", "OK:0");
    t("SELECT age FROM jdoc_v WHERE id = 3", "50");
    t("SELECT COLUMN_NAME, GENERATION_EXPRESSION FROM information_schema.COLUMNS WHERE TABLE_NAME = 'jdoc' AND COLUMN_NAME = 'nm'", "nm|doc ->> '$.name'");
    t("DROP VIEW jdoc_v", "OK:0");
    t("DROP TABLE jdoc", "OK:0");
    t("SELECT COLUMN_NAME, EXTRA FROM information_schema.COLUMNS WHERE TABLE_NAME = 'calcv' AND COLUMN_NAME <> 'a' ORDER BY ORDINAL_POSITION",
      "v|VIRTUAL GENERATED;w|VIRTUAL GENERATED;s|STORED GENERATED;p|STORED GENERATED");
    t("SHOW CREATE TABLE calcv", "calcv|CREATE TABLE `calcv` (\n  `a` int,\n  `v` int GENERATED ALWAYS AS (a + 1) VIRTUAL,\n"
      "  `w` int GENERATED ALWAYS AS (a * 2) VIRTUAL,\n  `s` int GENERATED ALWAYS AS (a - 1) STORED,\n  `p` int GENERATED ALWAYS AS (a) STORED,\n  KEY `calcv_v` (`v`)\n"
      ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin");
    // MO4: VECTOR(N) per gli embedding (testo [n,...], al più N numeri) e le distanze per la ricerca dei vicini
    t("CREATE TABLE emb (id INT PRIMARY KEY, v VECTOR(3), nome VARCHAR(10))", "OK:0");
    t("INSERT INTO emb VALUES (1,'[1,0,0]','a'),(2,'[0,1,0]','b'),(3,'[0,0,1]','c'),(4,'[0.9, 0.1, 0]','d'),(5,NULL,'e')", "OK:5");
    t("INSERT INTO emb VALUES (6,'[1,2,3,4]','x')", "ERR:Column 'v' holds vectors of at most 3 dimensions, got 4");
    t("INSERT INTO emb VALUES (6,'ciao','x')", "ERR:Column 'v' expects a vector like [1,2,3], got 'ciao'");
    t("INSERT INTO emb VALUES (6,'[1,2]','x')", "OK:1");
    t("UPDATE emb SET v='[1,1,1,1]' WHERE id=6", "ERR:at most 3 dimensions, got 4");
    t("UPDATE emb SET v=STRING_TO_VECTOR('[2,2,2]') WHERE id=6", "OK:1");
    t("SELECT id FROM emb ORDER BY VEC_DISTANCE_COSINE(v, '[1,0,0]') LIMIT 2", "5;1");   // NULL prima, come MySQL
    t("SELECT id, ROUND(VEC_DISTANCE_EUCLIDEAN(v, '[1,0,0]'), 4) FROM emb WHERE v IS NOT NULL ORDER BY 2, id LIMIT 3", "1|0;4|0.1414;2|1.4142");
    t("SELECT id FROM emb WHERE v IS NOT NULL ORDER BY DISTANCE(v, '[0,0,1]', 'DOT') DESC, id LIMIT 2", "6;3");
    t("SELECT VECTOR_TO_STRING(v) FROM emb WHERE id=4", "[9.00000e-01,1.00000e-01,0.00000e+00]");
    t("SELECT VECTOR_DIM(v), VECTOR_DIM(NULL) FROM emb WHERE id=6", "3|NULL");
    t("SELECT DISTANCE('[1,2]','[3,4]','DOT'), ROUND(DISTANCE('[1,2]','[3,4]','EUCLIDEAN'),4), ROUND(DISTANCE('[1,2]','[3,4]','COSINE'),5)", "11|2.8284|0.01613");
    t("SELECT VEC_DISTANCE_COSINE('[0,0]','[1,1]'), STRING_TO_VECTOR('[]'), VEC_TOTEXT('[0.1, 0.2]')", "NULL|[]|[0.1,0.2]");
    t("SELECT DISTANCE('[1,2]','[1,2,3]','DOT')", "ERR:Vector dimensions differ: 2 and 3");
    t("SELECT DISTANCE('[1,2]','[1,2]','MANHATTAN')", "ERR:unknown metric 'MANHATTAN'");
    t("SELECT VECTOR_DIM('[1,x]')", "ERR:Data cannot be converted to a valid vector");
    t("SELECT id FROM emb ORDER BY VEC_DISTANCE_COSINE(v, '[1,0]') LIMIT 1", "ERR:Vector dimensions differ: 3 and 2");
    t("SELECT id FROM emb ORDER BY EXP(id*1000) LIMIT 1", "ERR:DOUBLE value is out of range in 'exp'");   // prima diceva Out of memory
    t("SHOW CREATE TABLE emb", "emb|CREATE TABLE `emb` (\n  `id` int NOT NULL,\n  `v` vector(3),\n  `nome` varchar(10),\n  PRIMARY KEY (`id`)\n"
      ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin");
    t("SELECT DATA_TYPE, COLUMN_TYPE FROM information_schema.columns WHERE table_name='emb' AND column_name='v'", "vector|vector(3)");
    t("DROP TABLE emb", "OK:0");
    // MO5: SUM / AVG di interi senza il decimale a ogni riga; oltre BIGINT la somma resta esatta (DECIMAL, come MySQL)
    t("CREATE TABLE mo5 (id INT PRIMARY KEY, g INT, b BIGINT, d DECIMAL(6,2), f DOUBLE)", "OK:0");
    t("INSERT INTO mo5 VALUES (1,1,9223372036854775807,1.25,0.5),(2,1,1,NULL,1.5),(3,2,-5,2.50,NULL),(4,2,NULL,-0.75,2),(5,1,3,0.01,1)", "OK:5");
    t("SELECT g, SUM(id), AVG(id), SUM(b), AVG(b), SUM(d), AVG(d) FROM mo5 GROUP BY g ORDER BY g",
      "1|8|2.6667|9223372036854775811|3074457345618258603.6667|1.26|0.630000;2|7|3.5000|-5|-5.0000|1.75|0.875000");
    t("SELECT SUM(b), AVG(b), SUM(id + d), AVG(id + d), SUM(f), AVG(id * 1.5) FROM mo5", "9223372036854775806|2305843009213693951.5000|16.01|4.002500|5|4.50000");
    t("SELECT SUM(x), AVG(x) FROM (SELECT 7 AS x UNION ALL SELECT d FROM mo5 WHERE id = 1) t", "8.25|4.125000");
    t("SELECT SUM(x), AVG(x) FROM (SELECT 7 AS x UNION ALL SELECT 0.5e0) t", "7.5|3.75");
    t("SELECT SUM(x), AVG(x) FROM (SELECT 9223372036854775807 AS x UNION ALL SELECT 10 UNION ALL SELECT 2.5) t", "9223372036854775819.5|3074457345618258606.50000");
    t("SELECT SUM(b) FROM mo5 WHERE b > 0 AND id > 1", "4");
    t("DROP TABLE mo5", "OK:0");
    // LATERAL, APPLY, GENERATE_SERIES, JSON_TABLE
    t("CREATE TABLE lrep (id INT PRIMARY KEY, nome VARCHAR(10))", "OK:0");
    t("INSERT INTO lrep VALUES (1,'IT'),(2,'HR'),(3,'Vuoto')", "OK:3");
    t("CREATE TABLE ldip (id INT PRIMARY KEY, rep INT, nome VARCHAR(10), stip INT)", "OK:0");
    t("INSERT INTO ldip VALUES (1,1,'Ada',3000),(2,1,'Bruno',2500),(3,1,'Elena',2600),(4,2,'Carla',2800),(5,2,'Dario',2200)", "OK:5");
    t("SELECT r.nome, t.nome FROM lrep r JOIN LATERAL (SELECT nome, stip FROM ldip d WHERE d.rep = r.id ORDER BY stip DESC LIMIT 2) t ON TRUE ORDER BY r.id, t.stip DESC",
      "IT|Ada;IT|Elena;HR|Carla;HR|Dario");
    t("SELECT r.nome, t.n FROM lrep r LEFT JOIN LATERAL (SELECT COUNT(*) AS n FROM ldip d WHERE d.rep = r.id) t ON TRUE ORDER BY r.id", "IT|3;HR|2;Vuoto|0");
    t("SELECT r.nome, t.nome FROM lrep r OUTER APPLY (SELECT nome FROM ldip d WHERE d.rep = r.id AND stip > 2700) t ORDER BY r.id", "IT|Ada;HR|Carla;Vuoto|NULL");
    t("SELECT r.nome FROM lrep r CROSS APPLY (SELECT 1 AS x FROM ldip d WHERE d.rep = r.id LIMIT 1) t ORDER BY r.id", "IT;HR");
    t("SELECT r.nome, x.tot FROM lrep r, LATERAL (SELECT SUM(stip) AS tot FROM ldip WHERE ldip.rep = r.id) x WHERE x.tot > 5000", "IT|8100");
    t("SELECT * FROM generate_series(1, 4)", "1;2;3;4");
    t("SELECT g.n * 2 FROM GENERATE_SERIES(10, 1, -3) AS g(n)", "20;14;8;2");
    t("SELECT r.nome, s.generate_series FROM lrep r CROSS JOIN LATERAL GENERATE_SERIES(1, r.id) s WHERE r.id < 3 ORDER BY r.id, 2", "IT|1;HR|1;HR|2");
    t("SELECT * FROM generate_series(1, 2, 0)", "ERR:step cannot be zero");
    t("SELECT * FROM JSON_TABLE('[{\"a\":1,\"b\":\"x\"},{\"a\":2,\"c\":true}]', '$[*]' COLUMNS (n FOR ORDINALITY, a INT PATH '$.a', b VARCHAR(10) PATH '$.b', hc INT EXISTS PATH '$.c')) AS jt",
      "1|1|x|0;2|2|NULL|1");
    t("CREATE TABLE lord (id INT, righe TEXT)", "OK:0");
    t("INSERT INTO lord VALUES (1, '{\"items\":[{\"sku\":\"A\",\"q\":2},{\"sku\":\"B\",\"q\":1}]}'), (2, '{\"items\":[{\"sku\":\"C\",\"q\":5}]}')", "OK:2");
    t("SELECT o.id, SUM(j.q) FROM lord o JOIN JSON_TABLE(o.righe, '$.items[*]' COLUMNS (q INT PATH '$.q')) j GROUP BY o.id ORDER BY o.id", "1|3;2|5");
    t("SELECT o.id, j.sku FROM lord o, JSON_TABLE(o.righe, '$.items[*]' COLUMNS (sku VARCHAR(5) PATH '$.sku')) AS j WHERE j.sku <> 'B' ORDER BY j.sku", "1|A;2|C");
    // JSON_TABLE: NESTED PATH (anche più livelli e fratelli), ON EMPTY / ON ERROR
    t("SELECT * FROM JSON_TABLE('[{\"a\":\"x\",\"b\":[{\"c\":\"c1\",\"l\":[1,2]},{\"c\":\"c2\",\"l\":[]}]},{\"a\":\"y\",\"b\":[]}]', '$[*]' COLUMNS (top FOR ORDINALITY, a VARCHAR(10) PATH '$.a', NESTED PATH '$.b[*]' COLUMNS (c VARCHAR(10) PATH '$.c', o FOR ORDINALITY, NESTED PATH '$.l[*]' COLUMNS (l INT PATH '$')))) jt",
      "1|x|c1|1|1;1|x|c1|1|2;1|x|c2|2|NULL;2|y|NULL|NULL|NULL");
    t("SELECT * FROM JSON_TABLE('{\"n\":\"bob\",\"tel\":[\"1\",\"2\"],\"mail\":[\"m\"]}', '$' COLUMNS (n TEXT PATH '$.n', NESTED PATH '$.tel[*]' COLUMNS (tel TEXT PATH '$'), NESTED '$.mail[*]' COLUMNS (mail TEXT PATH '$'))) j",
      "bob|1|NULL;bob|2|NULL;bob|NULL|m");
    t("SELECT o.id, j.sku FROM lord o, JSON_TABLE(o.righe, '$' COLUMNS (NESTED PATH '$.items[*]' COLUMNS (sku VARCHAR(5) PATH '$.sku'))) j ORDER BY 1, 2", "1|A;1|B;2|C");
    t("SELECT * FROM JSON_TABLE('[{\"x\":\"abc\"},{\"y\":1},{\"x\":5}]', '$[*]' COLUMNS (x INT PATH '$.x' DEFAULT '-1' ON EMPTY DEFAULT '0' ON ERROR, y INT PATH '$.y' DEFAULT -9 ON EMPTY)) j",
      "0|-9;-1|1;5|-9");
    t("SELECT * FROM JSON_TABLE('[{\"y\":1}]', '$[*]' COLUMNS (x INT PATH '$.x' ERROR ON EMPTY)) j", "ERR:Missing value for JSON_TABLE column 'x'");
    t("SELECT * FROM JSON_TABLE('[{\"x\":[1]}]', '$[*]' COLUMNS (x INT PATH '$.x' NULL ON EMPTY ERROR ON ERROR)) j", "ERR:Can't store the value");
    t("SELECT * FROM JSON_TABLE('[{\"x\":{\"k\":1}}]', '$[*]' COLUMNS (x INT PATH '$.x', xs TEXT PATH '$.x')) j", "NULL|{\"k\":1}");
    t("SELECT * FROM JSON_TABLE('[1]', '$[*]' COLUMNS (NESTED PATH '$' COLUMNS (v INT PATH '$')) j", "ERR:");
    // ALTER TABLE con più operazioni (migrazioni di Laravel / Doctrine), CHANGE, ADD / DROP INDEX
    t("create table `lu` (`id` bigint unsigned not null auto_increment primary key, `name` varchar(255) not null, `email` varchar(255) not null)", "OK:0");
    t("insert into lu (name, email) values ('Anna', 'a@x.it')", "OK:1");
    t("alter table `lu` add unique `lu_email_unique`(`email`)", "OK:0");
    t("alter table `lu` add `votes` int not null default '0' after `name`, add `bio` text null, add index `lu_votes_index`(`votes`)", "OK:0");
    t("SELECT votes, bio FROM lu", "0|NULL");
    t("SELECT INDEX_NAME FROM information_schema.STATISTICS WHERE TABLE_NAME = 'lu' ORDER BY INDEX_NAME", "PRIMARY;lu_email_unique;lu_votes_index");
    t("alter table lu change bio about varchar(500) null, modify name varchar(100) not null", "OK:0");
    t("SELECT name, about FROM lu", "Anna|NULL");
    t("alter table lu drop index lu_votes_index, drop column votes", "OK:0");
    t("SELECT * FROM lu", "1|Anna|a@x.it|NULL");
    t("alter table lu add column x int, add column x int", "ERR:");
    t("CREATE TABLE lp (id INT PRIMARY KEY, uid BIGINT, CONSTRAINT lp_uid_fk FOREIGN KEY (uid) REFERENCES lu (id))", "OK:0");
    t("ALTER TABLE lp DROP FOREIGN KEY lp_uid_fk", "OK:0");
    t("INSERT INTO lp VALUES (1, 99)", "OK:1");
    // sequenze
    t("CREATE SEQUENCE fatt START WITH 100 INCREMENT BY 10", "OK:0");
    t("SELECT CURRVAL('fatt')", "ERR:not yet defined in this session");
    t("SELECT NEXTVAL('fatt'), NEXTVAL('fatt')", "100|110");
    t("SELECT CURRVAL('fatt'), LASTVAL()", "110|110");
    t("CREATE TABLE fseq (n BIGINT PRIMARY KEY, x VARCHAR(5))", "OK:0");
    t("INSERT INTO fseq VALUES (NEXT VALUE FOR fatt, 'a'), (fatt.NEXTVAL, 'b')", "OK:2");
    t("SELECT n FROM fseq ORDER BY n", "120;130");
    t("SELECT SETVAL('fatt', 500)", "500");
    t("SELECT nextval('fatt')", "510");
    t("ALTER SEQUENCE fatt RESTART WITH 1", "OK:0");
    t("SELECT nextval('fatt')", "1");
    t("CREATE SEQUENCE giro MINVALUE 1 MAXVALUE 3 CYCLE", "OK:0");
    t("SELECT nextval('giro'), nextval('giro'), nextval('giro'), nextval('giro')", "1|2|3|1");
    t("CREATE SEQUENCE fine MAXVALUE 1", "OK:0");
    t("SELECT nextval('fine')", "1");
    t("SELECT nextval('fine')", "ERR:reached the limit");
    t("CREATE SEQUENCE giu INCREMENT BY -1", "OK:0");
    t("SELECT nextval('giu'), nextval('giu')", "-1|-2");
    t("SELECT SEQUENCE_NAME FROM information_schema.SEQUENCES WHERE SEQUENCE_SCHEMA = 'rt' ORDER BY 1", "fatt;fine;giro;giu");
    t("CREATE SEQUENCE fatt", "ERR:already exists");
    t("DROP SEQUENCE giro", "OK:0");
    t("DROP SEQUENCE giro", "ERR:does not exist");
    t("DROP SEQUENCE IF EXISTS giro", "OK:0");
    // INTERVAL enorme (trovato dal fuzzer, P3.3): NULL, non più un overflow di intero (comportamento indefinito)
    t("SELECT DATE_ADD('2020-01-01', INTERVAL '99999999999999999999' DAY), DATE_ADD('2020-01-01', INTERVAL '1844674407370955161' SECOND)", "NULL|NULL");
    // RANGE con INTERVAL sulle date; query su più database
    t("CREATE TABLE incassi (g DATE, x INT)", "OK:0");
    t("INSERT INTO incassi VALUES ('2024-01-01',10),('2024-01-02',20),('2024-01-05',30),('2024-01-06',40),('2024-01-10',50)", "OK:5");
    t("SELECT g, SUM(x) OVER (ORDER BY g RANGE BETWEEN INTERVAL 2 DAY PRECEDING AND CURRENT ROW) FROM incassi ORDER BY g",
      "2024-01-01|10;2024-01-02|30;2024-01-05|30;2024-01-06|70;2024-01-10|50");
    t("CREATE DATABASE negozio", "OK:0");
    t("CREATE TABLE negozio.articolo (id INT PRIMARY KEY, nome VARCHAR(10))", "OK:0");
    t("INSERT INTO negozio.articolo VALUES (1, 'penna'), (2, 'zaino')", "OK:2");
    t("CREATE TABLE righe (art INT, qta INT)", "OK:0");
    t("INSERT INTO righe VALUES (1, 3), (2, 1), (1, 2)", "OK:3");
    t("SELECT a.nome, SUM(r.qta) FROM negozio.articolo a JOIN righe r ON r.art = a.id GROUP BY a.nome ORDER BY a.nome", "penna|5;zaino|1");
    t("SELECT nome FROM negozio.articolo WHERE id IN (SELECT art FROM rt.righe WHERE qta > 2)", "penna");
    t("CREATE TABLE copia_art (n VARCHAR(10))", "OK:0");
    t("INSERT INTO copia_art SELECT nome FROM negozio.articolo", "OK:2");
    t("DELETE FROM copia_art WHERE n = (SELECT nome FROM negozio.articolo WHERE id = 2)", "OK:1");
    t("SELECT n FROM copia_art", "penna");
    t("INSERT INTO negozio.articolo SELECT 3, 'gomma' FROM rt.righe LIMIT 1", "OK:1");
    t("SELECT COUNT(*) FROM negozio.articolo", "3");
    t("SHOW FUNCTION STATUS", "#7");
    t("SHOW PROCEDURE STATUS LIKE 'p%'", "#2");
    t("SELECT `Type` FROM (SHOW FUNCTION STATUS) AS s LIMIT 1", "ERR:");
    t("SHOW CREATE FUNCTION segno", "#1");
    t("USE vinc", "OK:0");
    // i vincoli restano dopo un riavvio
    db_shutdown();
    if (!db_init("sv_sql_test")) { printf("FAIL: reopen\n"); return 1; }
    // P3.12: chiavi di 12 / 16 / 10 colonne e una FK di 12 dopo il riavvio (il catalogo v8 scrive solo ncols colonne)
    t("USE rt", "OK:0");
    t("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,12,0,0,0,0)", "ERR:uplicate");
    t("INSERT INTO k16 VALUES (1,2,3,4,5,6,7,8,9,10,11,98,13,14,15,16)", "OK:1");          // diversa alla 12ª colonna
    t("SELECT c15 FROM k16 WHERE c0 = 1 AND c1 = 2 AND c2 = 3 AND c3 = 4 AND c4 = 5 AND c5 = 6 AND c6 = 7 AND c7 = 8 "
      "AND c8 = 9 AND c9 = 10 AND c10 = 11 AND c11 = 98", "16");
    t("INSERT INTO f10 VALUES (3, 1,2,3,4,5,6,7,8,9,10,11,77)", "ERR:oreign");
    t("INSERT INTO f10 VALUES (3, 1,2,3,4,5,6,7,8,9,10,11,99)", "OK:1");
    t("SELECT COUNT(*) FROM information_schema.statistics WHERE table_schema = 'rt' AND table_name = 'k16' AND index_name = 'uq'", "16");
    t("SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM information_schema.statistics WHERE table_schema = 'rt' "
      "AND table_name = 'k16' AND index_name = 'kk'", "c15,c14,c13,c12,c11,c10,c9,c8,c7,c6");
    t("DROP TABLE f10", "OK:0");
    t("DROP TABLE k16", "OK:0");
    t("USE vinc", "OK:0");
    t("INSERT INTO esame VALUES (2, 'BD1', 30, 0)", "ERR:Duplicate entry '2-BD1'");
    t("INSERT INTO esame VALUES (9, 'BD1', 30, 0)", "ERR:Foreign key");
    t("INSERT INTO studente VALUES (-1, 'X')", "ERR:CHECK constraint");
    t("USE uni", "OK:0");
    t("SELECT nome, anno_iscrizione FROM studente WHERE matricola = 1", "Anna|2024");    // colonna aggiunta, dopo il riavvio
    t("USE vinc", "OK:0");
    t("DELETE FROM studente WHERE matricola = 2", "OK:1");
    t("SELECT COUNT(*) FROM esame", "0");
    t("USE rt", "OK:0");                                                   // le routine restano dopo un riavvio
    t("SELECT fatt(6), giudizio(26)", "720|buono");
    t("SELECT @a", "NULL");                                                 // le @variabili no (sessione nuova)
    t("SELECT nextval('fatt')", "11");                                     // le sequenze sì (incremento 10)

    // trovati dal fuzzer (P3.3): SET incompleto in una routine (lettura oltre l'array), scala DECIMAL enorme
    t("CREATE PROCEDURE fz() BEGIN DECLARE a INT; SET a = 1, b END", "ERR:Expected '=' in SET");
    t("CREATE TABLE fzd (x DECIMAL(10,200))", "ERR:Too big scale");
    t("CREATE TABLE fzd (x DECIMAL(12,4))", "OK:0");
    t("INSERT INTO fzd VALUES (1.23456)", "OK:1");
    t("SELECT x FROM fzd", "1.2346");

    // P3.12: INSERT con più di 64 valori per riga (dump di tabelle larghe), DROP / CHECK TABLE con più di 16 tabelle
    {
        static char q[16384];
        size_t o = (size_t)snprintf(q, sizeof(q), "CREATE TABLE larga (c0 INT PRIMARY KEY");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", c%d INT", i);
        snprintf(q + o, sizeof(q) - o, ")");
        t(q, "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "INSERT INTO larga VALUES (0");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, "), (100");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", 100 + i);
        snprintf(q + o, sizeof(q) - o, ")");
        t(q, "OK:2");
        t("SELECT c1, c69 FROM larga WHERE c0 = 100", "101|169");
        char drop[2048] = "DROP TABLE", chk[2048] = "CHECK TABLE";
        for (int i = 0; i < 20; i++) {
            snprintf(q, sizeof(q), "CREATE TABLE molte%d (id INT)", i);
            t(q, "OK:0");
            size_t dl = strlen(drop), cl = strlen(chk);
            snprintf(drop + dl, sizeof(drop) - dl, "%s molte%d", i ? "," : "", i);
            snprintf(chk + cl, sizeof(chk) - cl, "%s molte%d", i ? "," : "", i);
        }
        QueryResult* r = db_execute(chk);
        if (!r || !r->success || r->num_rows != 20) { printf("FAIL: CHECK TABLE 20 tables: %s\n", r ? r->error : "null"); failed++; }
        tests++;
        db_result_free(r);
        t(drop, "OK:0");
        t("SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE 'molte%'", "0");
        // in una routine ogni tabella della lista deve essere TEMPORARY della routine (prima solo la prima)
        t("CREATE PROCEDURE pdrop() BEGIN CREATE TEMPORARY TABLE tdr (id INT); DROP TABLE tdr, larga; END", "OK:0");
        t("CALL pdrop()", "ERR:Only TEMPORARY tables");
        t("SELECT COUNT(*) FROM larga", "2");
    }
    // P1.14: intervallo con estremi interi esatti: le condizioni dell'intervallo non si ricontrollano; gli altri casi sì
    {
        t("CREATE TABLE rng (id INT PRIMARY KEY, v INT)", "OK:0");
        t("INSERT INTO rng SELECT g.n, g.n % 7 FROM GENERATE_SERIES(1, 300) AS g(n)", "OK:300");
        t("SELECT COUNT(*), MIN(id), MAX(id) FROM rng WHERE id BETWEEN 10 AND 20", "11|10|20");
        t("SELECT COUNT(*) FROM rng WHERE id >= 10 AND id <= 20 AND v > 3", "6");
        t("SELECT COUNT(*), MIN(id), MAX(id) FROM rng WHERE id > 10 AND id < 20", "9|11|19");
        t("SELECT COUNT(*), MIN(id), MAX(id) FROM rng WHERE id BETWEEN 9.5 AND 12.5", "3|10|12");
        t("SELECT COUNT(*), MIN(id), MAX(id) FROM rng WHERE id BETWEEN '15' AND '17'", "3|15|17");
        t("SELECT COUNT(*) FROM rng WHERE id >= 290", "11");
        t("SELECT COUNT(*) FROM rng WHERE id <= 5 AND id >= 3", "3");
        t("SELECT COUNT(*) FROM rng WHERE id BETWEEN 20 AND 10", "0");
        t("SELECT COUNT(*) FROM rng WHERE id BETWEEN -5 AND 2", "2");
        t("DROP TABLE rng", "OK:0");
    }
    // P3.12 (d): routine con più di 32 parametri, SELECT … INTO oltre 16 variabili, DELETE multi-tabella oltre 8
    // bersagli (e un bersaglio oltre la 16ª tabella del FROM), USING / UPDATE OF oltre 8 colonne, più di 8 database
    {
        static char q[16384];
        size_t o = (size_t)snprintf(q, sizeof(q), "CREATE PROCEDURE p40(OUT s INT");
        for (int i = 1; i <= 40; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", IN a%d INT", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, ") BEGIN SET s = a1");
        for (int i = 2; i <= 40; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " + a%d", i);
        snprintf(q + o, sizeof(q) - o, "; END");
        t(q, "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "CALL p40(@s");
        for (int i = 1; i <= 40; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", i);
        snprintf(q + o, sizeof(q) - o, ")");
        t(q, "OK:0");
        t("SELECT @s", "820");
        t("CALL p40(@s, 1)", "ERR:expects 41 arguments, got 2");
        o = (size_t)snprintf(q, sizeof(q), "CREATE FUNCTION f40(a1 INT");
        for (int i = 2; i <= 40; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", a%d INT", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, ") RETURNS INT RETURN a1 * a40");
        t(q, "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "SELECT f40(2");
        for (int i = 2; i <= 40; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", i);
        snprintf(q + o, sizeof(q) - o, ")");
        t(q, "80");
        o = (size_t)snprintf(q, sizeof(q), "CREATE PROCEDURE ptroppi(a0 INT");
        for (int i = 1; i <= 1024; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", a%d INT", i);
        snprintf(q + o, sizeof(q) - o, ") BEGIN END");
        t(q, "ERR:Too many parameters (max 1024)");
        t("DROP PROCEDURE p40", "OK:0");
        t("DROP FUNCTION f40", "OK:0");

        o = (size_t)snprintf(q, sizeof(q), "SELECT 1");
        for (int i = 2; i <= 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, " INTO @v1");
        for (int i = 2; i <= 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", @v%d", i);
        t(q, "OK:1");
        t("SELECT @v1, @v17, @v20", "1|17|20");

        // 20 tabelle: DELETE di 10 in una volta, poi di una sola che nel FROM viene dopo la 16ª
        for (int i = 0; i < 20; i++) {
            snprintf(q, sizeof(q), "CREATE TABLE dm%d (id INT PRIMARY KEY)", i);
            t(q, "OK:0");
            snprintf(q, sizeof(q), "INSERT INTO dm%d VALUES (1), (2)", i);
            t(q, "OK:2");
        }
        o = (size_t)snprintf(q, sizeof(q), "DELETE dm0");
        for (int i = 1; i < 10; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", dm%d", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, " FROM dm0");
        for (int i = 1; i < 10; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " JOIN dm%d ON dm%d.id = dm0.id", i, i);
        snprintf(q + o, sizeof(q) - o, " WHERE dm0.id = 1");
        t(q, "OK:10");
        t("SELECT (SELECT COUNT(*) FROM dm0) + (SELECT COUNT(*) FROM dm9) + (SELECT COUNT(*) FROM dm10)", "4");
        o = (size_t)snprintf(q, sizeof(q), "DELETE x18 FROM dm0 x0");
        for (int i = 1; i < 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " JOIN dm%d x%d ON x%d.id = x0.id", i, i, i);
        snprintf(q + o, sizeof(q) - o, " WHERE x0.id = 2");
        t(q, "OK:1");
        t("SELECT COUNT(*) FROM dm18", "1");
        t("SELECT COUNT(*) FROM dm17", "2");
        o = (size_t)snprintf(q, sizeof(q), "DROP TABLE dm0");
        for (int i = 1; i < 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", dm%d", i);
        t(q, "OK:0");

        // JOIN … USING e UPDATE OF con 10 colonne
        const char* cols = "c0 INT, c1 INT, c2 INT, c3 INT, c4 INT, c5 INT, c6 INT, c7 INT, c8 INT, c9 INT";
        const char* names = "c0, c1, c2, c3, c4, c5, c6, c7, c8, c9";
        snprintf(q, sizeof(q), "CREATE TABLE ua (%s)", cols);
        t(q, "OK:0");
        snprintf(q, sizeof(q), "CREATE TABLE ub (%s)", cols);
        t(q, "OK:0");
        t("INSERT INTO ua VALUES (0, 1, 2, 3, 4, 5, 6, 7, 8, 9), (0, 1, 2, 3, 4, 5, 6, 7, 8, 0)", "OK:2");
        t("INSERT INTO ub VALUES (0, 1, 2, 3, 4, 5, 6, 7, 8, 9)", "OK:1");
        snprintf(q, sizeof(q), "SELECT COUNT(*), MAX(c9) FROM ua JOIN ub USING (%s)", names);
        t(q, "1|9");
        t("CREATE TABLE ulog (n INT)", "OK:0");
        snprintf(q, sizeof(q), "CREATE TRIGGER uof AFTER UPDATE OF %s ON ua FOR EACH ROW INSERT INTO ulog VALUES (NEW.c9)", names);
        t(q, "OK:0");
        t("UPDATE ua SET c9 = 19 WHERE c9 = 9", "OK:1");                     // c9 è la 10ª colonna della lista
        t("SELECT n FROM ulog", "19");
        t("DROP TABLE ua, ub, ulog", "OK:0");

        // OVER con più di 8 espressioni in PARTITION BY e ORDER BY (erano 8), anche da WINDOW w AS (...)
        t("CREATE TABLE wk (a INT, b INT, c INT, d INT, e INT, f INT, g INT, h INT, i INT, j INT)", "OK:0");
        t("INSERT INTO wk VALUES (1,1,1,1,1,1,1,1,1,1), (1,1,1,1,1,1,1,1,1,2), (1,1,1,1,1,1,1,1,2,1)", "OK:3");
        t("SELECT j, ROW_NUMBER() OVER (PARTITION BY a, b, c, d, e, f, g, h, i ORDER BY a, b, c, d, e, f, g, h, i, j DESC) "
          "FROM wk ORDER BY i, j", "1|2;2|1;1|1");
        t("SELECT COUNT(*) OVER w FROM wk WHERE i = 1 WINDOW w AS (PARTITION BY a, b, c, d, e, f, g, h, i ORDER BY j, a, b, c, d, e, f, g, h ROWS "
          "BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) ORDER BY j", "2;2");
        t("DROP TABLE wk", "OK:0");

        // WITH x(20 colonne) (erano 16), alias(10 colonne) di una funzione tabella (erano 8, con un messaggio sbagliato),
        // RETURNING con 70 espressioni (erano 64) e RETURNING *, * oltre 1024 colonne rifiutato prima di scrivere,
        // EXECUTE … USING con 70 variabili (erano 64)
        o = (size_t)snprintf(q, sizeof(q), "WITH x(c1");
        for (int i = 2; i <= 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", c%d", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, ") AS (SELECT 1");
        for (int i = 2; i <= 20; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", %d", i);
        snprintf(q + o, sizeof(q) - o, ") SELECT c1 + c20 FROM x");
        t(q, "21");
        t("SELECT * FROM JSON_TABLE('[[1,2,3,4,5,6,7,8,9,10]]', '$[*]' COLUMNS (a INT PATH '$[0]', b INT PATH '$[1]', "
          "c INT PATH '$[2]', d INT PATH '$[3]', e INT PATH '$[4]', f INT PATH '$[5]', g INT PATH '$[6]', h INT PATH '$[7]', "
          "i INT PATH '$[8]', j INT PATH '$[9]')) AS jt(k1, k2, k3, k4, k5, k6, k7, k8, k9, k10) WHERE k10 = 10", "1|2|3|4|5|6|7|8|9|10");
        t("CREATE TABLE rr (id INT PRIMARY KEY, v INT)", "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "INSERT INTO rr VALUES (1, 5) RETURNING id");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", v + %d", i);
        QueryResult* rr = db_execute(q);
        if (!rr || !rr->success || rr->num_cols != 70 || rr->num_rows != 1) { printf("FAIL: RETURNING 70 expressions: %s\n", rr ? rr->error : "null"); failed++; }
        tests++;
        db_result_free(rr);
        o = (size_t)snprintf(q, sizeof(q), "CREATE TABLE rw (c0 INT");
        for (int i = 1; i < 600; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", c%d INT", i);
        snprintf(q + o, sizeof(q) - o, ")");
        t(q, "OK:0");
        t("INSERT INTO rw (c0) VALUES (1) RETURNING *, *", "ERR:Too many RETURNING columns (max 1024)");
        t("SELECT COUNT(*) FROM rw", "0");                               // rifiutato prima di scrivere
        t("DROP TABLE rr, rw", "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "PREPARE somma FROM 'SELECT ?");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " + ?");
        snprintf(q + o, sizeof(q) - o, "'");
        t(q, "OK:0");
        t("SET @u = 2", "OK:0");
        o = (size_t)snprintf(q, sizeof(q), "EXECUTE somma USING @u");
        for (int i = 1; i < 70; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, ", @u");
        t(q, "140");
        t("DEALLOCATE PREPARE somma", "OK:0");

        // 10 database in uno statement (erano 8)
        for (int i = 0; i < 10; i++) {
            snprintf(q, sizeof(q), "CREATE DATABASE mdb%d", i);
            t(q, "OK:0");
            snprintf(q, sizeof(q), "CREATE TABLE mdb%d.t (id INT)", i);
            t(q, "OK:0");
            snprintf(q, sizeof(q), "INSERT INTO mdb%d.t VALUES (%d)", i, i);
            t(q, "OK:1");
        }
        o = (size_t)snprintf(q, sizeof(q), "SELECT x0.id");
        for (int i = 1; i < 10; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " + x%d.id", i);
        o += (size_t)snprintf(q + o, sizeof(q) - o, " FROM mdb0.t x0");
        for (int i = 1; i < 10; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, " CROSS JOIN mdb%d.t x%d", i, i);
        t(q, "45");
        for (int i = 0; i < 10; i++) {
            snprintf(q, sizeof(q), "DROP DATABASE mdb%d", i);
            t(q, "OK:0");
        }
    }

    // WHERE indicizzata = v ORDER BY intera LIMIT n: prima la colonna dell'ordinamento, poi le righe intere (rids_rows_top)
    {
        t("CREATE TABLE ptk (id INT PRIMARY KEY, g INT, v INT, w INT, KEY ptk_g (g))", "OK:0");
        char q[64000];
        size_t o = (size_t)snprintf(q, sizeof(q), "INSERT INTO ptk VALUES ");
        for (int i = 0; i < 400; i++)   // id dati in ordine sparso, v con molti pari merito, w nullo ogni 7
            o += (size_t)snprintf(q + o, sizeof(q) - o, "%s(%d,%d,%d,%s)", i ? "," : "", (i * 37) % 400, i % 4, i % 10,
                                  i % 7 ? "1" : "NULL");
        t(q, "OK:400");
        t("UPDATE ptk SET w = id WHERE w IS NOT NULL", "OK:342");
        t("SELECT id FROM ptk WHERE g = 1 ORDER BY id LIMIT 3", "1;5;9");
        t("SELECT id FROM ptk WHERE g = 1 ORDER BY id DESC LIMIT 2", "397;393");
        t("SELECT id FROM ptk WHERE g = 1 ORDER BY id LIMIT 2 OFFSET 3", "13;17");
        t("SELECT id FROM ptk WHERE g = 2 AND id % 3 = 0 ORDER BY id LIMIT 3", "6;18;30");
        t("SELECT COUNT(*) FROM (SELECT id FROM ptk WHERE g = 0 ORDER BY v LIMIT 5) x", "5");
        t("SELECT v FROM ptk WHERE g = 0 ORDER BY v LIMIT 3", "0;0;0");
        t("SELECT w FROM ptk WHERE g = 3 ORDER BY w DESC LIMIT 2", "399;395");
        t("SELECT COUNT(*) FROM (SELECT w FROM ptk WHERE g = 3 ORDER BY w DESC LIMIT 100) x WHERE w IS NULL", "15");
        t("SELECT w FROM ptk WHERE g = 3 ORDER BY w DESC LIMIT 1 OFFSET 86", "NULL");
        t("SELECT id FROM ptk WHERE g = 9 ORDER BY id LIMIT 3", "");
        t("DROP TABLE ptk", "OK:0");
    }

    // liste dell'indice in ordine di chiave primaria (RidList.pk_sorted): stessi risultati della via che ordina, dopo
    // inserimenti in ordine, cancellazioni nel mezzo, UPDATE della chiave e di altre colonne, ROLLBACK
    {
        t("CREATE TABLE pso (id INT PRIMARY KEY, g INT, v INT, KEY pso_g (g))", "OK:0");
        char q[64000];
        size_t o = (size_t)snprintf(q, sizeof(q), "INSERT INTO pso VALUES ");
        for (int i = 1; i <= 600; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, "%s(%d,%d,%d)", i > 1 ? "," : "", i, i % 3, i % 17);
        t(q, "OK:600");
        const char* steps[] = {
            "SELECT 1",
            "DELETE FROM pso WHERE id IN (3, 6, 9, 300)",
            "UPDATE pso SET v = v + 1 WHERE g = 0",
            "UPDATE pso SET id = id - 1000 WHERE id = 597",           // chiave primaria più bassa: la lista perde l'ordine
            "INSERT INTO pso VALUES (2000, 0, 1), (1500, 0, 2)",      // in coda ma non crescenti
            "BEGIN", "DELETE FROM pso WHERE id = 12", "INSERT INTO pso VALUES (6, 0, 5)", "ROLLBACK",
            "UPDATE pso SET g = 0 WHERE id = 1",                      // cambia la chiave dell'indice
        };
        for (int k = 0; k < (int)(sizeof(steps) / sizeof(steps[0])); k++) {
            QueryResult* w = db_execute(steps[k]);
            if (!w || !w->success) { tests++; failed++; printf("FAIL setup %s: %s\n", steps[k], w ? w->error : "null"); }
            db_result_free(w);
            for (int g = 0; g < 3; g++)
                for (int d = 0; d < 2; d++) {
                    char a[256], b[256], ra[8192], rb[8192];
                    snprintf(a, sizeof(a), "SELECT id, v FROM pso WHERE g = %d ORDER BY id%s LIMIT 7", g, d ? " DESC" : "");
                    snprintf(b, sizeof(b), "SELECT id, v FROM pso WHERE g = %d ORDER BY id + 0%s LIMIT 7", g, d ? " DESC" : "");
                    QueryResult* x = db_execute(a);
                    QueryResult* y = db_execute(b);
                    ra[0] = rb[0] = '\0';
                    if (x && x->success) render(x, ra, sizeof(ra));
                    if (y && y->success) render(y, rb, sizeof(rb));
                    tests++;
                    if (!x || !x->success || strcmp(ra, rb)) { failed++; printf("FAIL after '%s': %s\n   got:      %s\n   expected: %s\n", steps[k], a, ra, rb); }
                    db_result_free(x);
                    db_result_free(y);
                }
        }
        t("SELECT id FROM pso WHERE g = 0 AND v > 10 ORDER BY id LIMIT 2", "#2");
        t("DROP TABLE pso", "OK:0");
    }

    // P1.15: indici in memoria oltre il limite (qui 1 byte) -> alberi su disco e indici pigri a ogni checkpoint.
    // Le letture con l'indice devono dare quello che dà la scansione, fra scritture, ROLLBACK, checkpoint e riavvio
    {
        db_set_index_memory(1);
        t("CREATE TABLE shr (id INT PRIMARY KEY, g INT, c VARCHAR(10), KEY shr_g (g), KEY shr_c (c))", "OK:0");
        char q[64000];
        size_t o = (size_t)snprintf(q, sizeof(q), "INSERT INTO shr VALUES ");
        for (int i = 1; i <= 400; i++) o += (size_t)snprintf(q + o, sizeof(q) - o, "%s(%d,%d,'c%d')", i > 1 ? "," : "", i, i % 7, i % 11);
        t(q, "OK:400");
        t("SELECT COUNT(*) FROM shr WHERE g = 3", "57");
        t("SELECT COUNT(*) FROM shr WHERE c = 'c3'", "37");
        size_t before = executor_index_bytes();
        t("CHECKPOINT", "OK:0");
        size_t after = executor_index_bytes();
        tests++;
        if (!(before > 10000 && after < before / 4)) { failed++; printf("FAIL index memory not reduced by the checkpoint: %zu -> %zu bytes\n", before, after); }
        unsigned seed = 12345;
        int bad = 0;
        for (int step = 0; step < 160 && bad < 3; step++) {
            int k = (int)(rand_r(&seed) % 9);
            int a = 1 + (int)(rand_r(&seed) % 450), b = (int)(rand_r(&seed) % 9);
            switch (k) {
                case 0: snprintf(q, sizeof(q), "INSERT INTO shr VALUES (%d, %d, 'c%d')", 1000 + step, b, a % 11); break;
                case 1: snprintf(q, sizeof(q), "DELETE FROM shr WHERE id = %d", a); break;
                case 2: snprintf(q, sizeof(q), "UPDATE shr SET g = %d WHERE id = %d", b, a); break;
                case 3: snprintf(q, sizeof(q), "UPDATE shr SET c = 'c%d' WHERE g = %d", a % 11, b); break;
                case 4: snprintf(q, sizeof(q), "UPDATE shr SET id = id + 5000 WHERE id = %d", a); break;
                case 5: snprintf(q, sizeof(q), "CHECKPOINT"); break;
                case 6: snprintf(q, sizeof(q), "BEGIN; DELETE FROM shr WHERE g = %d; UPDATE shr SET g = g + 1 WHERE id < %d; ROLLBACK", b, a); break;
                case 7: snprintf(q, sizeof(q), "CHECKPOINT"); break;
                default: snprintf(q, sizeof(q), "UPDATE shr SET g = g WHERE id = %d", a); break;
            }
            QueryResult* w = db_execute(q);
            db_result_free(w);
            if (step == 80) {                                     // riavvio a metà: gli alberi scritti tornano dal catalogo
                char curdb[128];
                snprintf(curdb, sizeof(curdb), "USE %s", db_current_database() ? db_current_database() : "shop");
                db_shutdown();
                if (!db_init("sv_sql_test")) { printf("FAIL: reopen (index memory)\n"); failed++; break; }
                db_set_index_memory(1);
                QueryResult* u = db_execute(curdb);
                db_result_free(u);
            }
            for (int v = 0; v < 6; v++) {
                char x[256], y[256], rx[8192], ry[8192];
                int g = v % 7;
                switch (v) {
                    case 0: snprintf(x, sizeof(x), "SELECT id, g, c FROM shr WHERE id = %d", a);
                            snprintf(y, sizeof(y), "SELECT id, g, c FROM shr WHERE id + 0 = %d", a); break;
                    case 1: snprintf(x, sizeof(x), "SELECT COUNT(*), SUM(id) FROM shr WHERE g = %d", b % 7);
                            snprintf(y, sizeof(y), "SELECT COUNT(*), SUM(id) FROM shr WHERE g + 0 = %d", b % 7); break;
                    case 2: snprintf(x, sizeof(x), "SELECT COUNT(*), SUM(id) FROM shr WHERE c = 'c%d'", a % 11);
                            snprintf(y, sizeof(y), "SELECT COUNT(*), SUM(id) FROM shr WHERE CONCAT(c, '') = 'c%d'", a % 11); break;
                    case 3: snprintf(x, sizeof(x), "SELECT id FROM shr WHERE g = %d ORDER BY id LIMIT 4", g);
                            snprintf(y, sizeof(y), "SELECT id FROM shr WHERE g + 0 = %d ORDER BY id LIMIT 4", g); break;
                    case 4: snprintf(x, sizeof(x), "SELECT id FROM shr WHERE g = %d ORDER BY id DESC LIMIT 4", b % 7);
                            snprintf(y, sizeof(y), "SELECT id FROM shr WHERE g + 0 = %d ORDER BY id DESC LIMIT 4", b % 7); break;
                    default: snprintf(x, sizeof(x), "SELECT COUNT(*) FROM shr WHERE id BETWEEN %d AND %d", a, a + 60);
                             snprintf(y, sizeof(y), "SELECT COUNT(*) FROM shr WHERE id + 0 BETWEEN %d AND %d", a, a + 60); break;
                }
                QueryResult* rx_ = db_execute(x);
                QueryResult* ry_ = db_execute(y);
                rx[0] = ry[0] = '\0';
                if (rx_ && rx_->success) render(rx_, rx, sizeof(rx)); else snprintf(rx, sizeof(rx), "ERR %s", rx_ ? rx_->error : "");
                if (ry_ && ry_->success) render(ry_, ry, sizeof(ry)); else snprintf(ry, sizeof(ry), "ERR %s", ry_ ? ry_->error : "");
                tests++;
                if (strcmp(rx, ry)) { failed++; bad++; printf("FAIL index memory step %d after '%s': %s\n   index: %s\n   scan:  %s\n", step, q, x, rx, ry); }
                db_result_free(rx_);
                db_result_free(ry_);
            }
        }
        t("DROP TABLE shr", "OK:0");
        db_set_index_memory(0);
    }

    {   // P1.21: alberi costruiti alla chiusura leggendo la tabella con un ordinamento esterno (blocco da 4 KB: decine di
        // run su file temporanei, fusi), anche nella forma con una voce per riga (1 200 righe per valore di g)
        executor_set_tree_sort_block(4096);
        t("CREATE TABLE ext (id INT PRIMARY KEY, g INT, c VARCHAR(20), KEY kg (g), KEY kc (c))", "OK:0");
        t("INSERT INTO ext SELECT x, x % 5 - 2, CASE WHEN x % 13 = 0 THEN NULL ELSE CONCAT('k', x % 97) END FROM GENERATE_SERIES(1, 6000) AS gs(x)", "OK:6000");
        char curdb[128];
        snprintf(curdb, sizeof(curdb), "USE %s", db_current_database() ? db_current_database() : "shop");
        db_shutdown();
        executor_set_tree_sort_block(0);
        if (!db_init("sv_sql_test")) { printf("FAIL: reopen (external sort)\n"); failed++; }
        QueryResult* u = db_execute(curdb);
        db_result_free(u);
        t("SELECT COUNT(*), SUM(id) FROM ext WHERE g = -2", "1200|3603000");
        t("SELECT COUNT(*), SUM(id) FROM ext WHERE c = 'k5'", "58|172271");
        t("SELECT id FROM ext WHERE g = 1 ORDER BY id DESC LIMIT 3", "5998;5993;5988");
        t("SELECT COUNT(*) FROM ext WHERE c IS NULL", "461");
        t("SELECT COUNT(*), MIN(g), MAX(g) FROM ext WHERE g BETWEEN -1 AND 1", "3600|-1|1");   // chiavi negative e positive in ordine
        t("SELECT COUNT(*) FROM ext WHERE g < 0", "2400");
        {
            QueryResult* e = db_execute("EXPLAIN SELECT id FROM ext WHERE c = 'k5'");
            char buf[4096] = "";
            if (e && e->success) render(e, buf, sizeof(buf));
            tests++;
            if (!strstr(buf, "B+tree on disk")) { failed++; printf("FAIL external-sort tree not used after restart: %s\n", buf); }
            db_result_free(e);
        }
        t("DROP TABLE ext", "OK:0");
    }

    {   // risultati in due allocazioni: db_result_own_rows riporta ogni riga a un blocco a sé (la GUI le cambia)
        QueryResult* r = db_execute("SELECT x, CONCAT('v', x) FROM GENERATE_SERIES(1, 300) AS g(x)");
        tests++;
        if (!r || !r->success || !r->block_cells || r->num_rows != 300) { failed++; printf("FAIL block result\n"); }
        else {
            bool ok = db_result_own_rows(r) && !r->block_cells;
            for (int i = 0; ok && i < r->num_rows; i++) {
                char want[16];
                snprintf(want, sizeof(want), "v%d", i + 1);
                ok = !strcmp(r->rows[i].cells[1].value, want);
            }
            if (ok) { free(r->rows[7].cells); r->rows[7] = r->rows[--r->num_rows]; }   // come result_remove_row
            if (!ok) { failed++; printf("FAIL db_result_own_rows\n"); }
        }
        db_result_free(r);
    }

    {   // B7: ROLLBACK disfa l'indice in memoria con chiavi corte (nella voce del diario) e lunghe (a parte), intorno a 22
        // caratteri; BEGIN, COMMIT e ROLLBACK, analizzati una volta sola, si ripetono in ogni grafia
        char q[400], k[64];
        t("CREATE TABLE ijk (id INT PRIMARY KEY, k VARCHAR(80) UNIQUE)", "OK:0");
        t("INSERT INTO ijk VALUES (1, 'base')", "OK:1");
        t("SELECT id FROM ijk WHERE k = 'base'", "1");                          // (indice costruito)
        static const char* const tx[][2] = { { "BEGIN", "ROLLBACK" }, { "begin", "rollback" }, { "Begin", "RollBack" } };
        static const int len[] = { 1, 21, 22, 23, 24, 60 };
        for (int i = 0; i < 18; i++) {
            int l = len[i / 3];
            memset(k, 'a' + i, (size_t)l);
            k[l] = '\0';
            t(tx[i % 3][0], "OK:0");
            snprintf(q, sizeof(q), "INSERT INTO ijk VALUES (2, '%s')", k); t(q, "OK:1");
            t("SAVEPOINT s", "OK:0");
            snprintf(q, sizeof(q), "UPDATE ijk SET k = '%s-' WHERE id = 2", k); t(q, "OK:1");
            t("DELETE FROM ijk WHERE k = 'base'", "OK:1");
            t("ROLLBACK TO s", "OK:0");
            snprintf(q, sizeof(q), "SELECT id FROM ijk WHERE k = '%s'", k); t(q, "2");
            t("SELECT id FROM ijk WHERE k = 'base'", "1");
            t(tx[i % 3][1], "OK:0");
            t(q, "");
            t("SELECT COUNT(*) FROM ijk", "1");
            t("BEGIN", "OK:0");                                                  // stessa chiave: libera, e confermata
            snprintf(q, sizeof(q), "INSERT INTO ijk VALUES (%d, '%s')", 100 + i, k); t(q, "OK:1");
            t(i & 1 ? "COMMIT" : "commit", "OK:0");
            t("ROLLBACK", "OK:0");
            snprintf(q, sizeof(q), "DELETE FROM ijk WHERE k = '%s'", k); t(q, "OK:1");
        }
        t("DROP TABLE ijk", "OK:0");
    }

    {   // C2: SELECT di sole colonne scritta direttamente nel risultato: ogni riga vale quanto quella di ORDER BY (strada normale)
        t("CREATE TABLE dr (id INT PRIMARY KEY, b BIGINT, bu BIGINT UNSIGNED, f FLOAT, d DECIMAL(12,3), o BOOL, s VARCHAR(20), x TEXT, dt DATE)", "OK:0");
        t("INSERT INTO dr VALUES (-2147483648, -9223372036854775808, 18446744073709551615, 0.1, -12.5, TRUE, '', REPEAT('z', 20000), '2024-02-29'), "
          "(2147483647, 9223372036854775807, 9223372036854775808, -1e30, 0, FALSE, 'NULL', 'a', NULL), "
          "(0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)", "OK:3");
        const char* cols[] = { "id", "b", "bu", "f", "d", "o", "s", "x", "dt", "id, b, bu, f, d, o, s, x, dt", "*", "s, id, s AS due" };
        const char* conds[] = { "", " WHERE id >= 0", " WHERE id BETWEEN -5 AND 5", " WHERE s IS NULL", " WHERE id = 7", " WHERE LENGTH(x) > 5" };
        for (int i = 0; i < 12; i++) for (int j = 0; j < 6; j++) {
            char q[200], o[230];
            snprintf(q, sizeof(q), "SELECT %s FROM dr%s", cols[i], conds[j]);
            snprintf(o, sizeof(o), "%s ORDER BY dr.id", q);
            QueryResult* a = db_execute(q);
            QueryResult* b = db_execute(o);
            bool same = a && b && a->success && b->success && a->num_rows == b->num_rows && a->num_cols == b->num_cols;
            for (int r = 0; same && r < a->num_rows; r++) for (int c = 0; same && c < a->num_cols; c++) {
                bool hit = false;                              // (senza ORDER BY l'ordine delle righe è libero)
                for (int k = 0; !hit && k < b->num_rows; k++) {
                    hit = true;
                    for (int z = 0; hit && z < a->num_cols; z++) {
                        const Cell* u = &a->rows[r].cells[z];
                        const Cell* w = &b->rows[k].cells[z];
                        hit = u->type == w->type && u->is_null == w->is_null && strcmp(u->value, w->value) == 0;
                    }
                }
                same = hit;
            }
            tests++;
            if (!same) { failed++; printf("FAIL direct rows: %s\n", q); }
            db_result_free(a);
            db_result_free(b);
        }
        t("SELECT id, b, bu, f, d, o, s FROM dr WHERE id < 0", "-2147483648|-9223372036854775808|18446744073709551615|0.1|-12.500|1|");
        t("SELECT id FROM dr WHERE id = 7", "");
        t("SELECT s FROM dr WHERE id >= 0 LIMIT 1", "NULL");
        t("SELECT id FROM dr WHERE 1 / 0 IS NULL AND id = 0", "0");
        t("DROP TABLE dr", "OK:0");
    }

    // C3: il controllo dei doppioni saltato per le chiavi crescenti oltre il massimo non deve lasciarne passare nessuno
    {
        #define DUP "ERR:Duplicate entry"
        t("CREATE TABLE bk (id INT PRIMARY KEY, u BIGINT UNSIGNED UNIQUE, a INT, b INT, UNIQUE (a, b))", "OK:0");
        t("INSERT INTO bk VALUES (1, 1, 1, 1), (1, 2, 1, 2)", DUP);                       // indice vuoto, vicini
        t("INSERT INTO bk VALUES (1, 1, 1, 1), (2, 2, 1, 2), (1, 3, 1, 3)", DUP);         // non vicini
        t("INSERT INTO bk VALUES (3, 1, 1, 1), (2, 2, 1, 2), (3, 3, 1, 3)", DUP);         // non crescenti
        t("INSERT INTO bk VALUES (-5, 1, 1, 1), (-3, 2, 1, 2), (0, 3, 1, 3)", "OK:3");
        t("INSERT INTO bk VALUES (-3, 9, 9, 9)", DUP);
        t("INSERT INTO bk VALUES (-4, 9, 9, 9), (0, 10, 9, 10)", DUP);
        t("INSERT INTO bk VALUES (0, 9, 9, 9), (1, 10, 9, 10)", DUP);                     // il primo è il massimo
        t("INSERT INTO bk VALUES (10, 3, 9, 9)", DUP);                                    // solo la seconda chiave
        t("INSERT INTO bk VALUES (10, 9, 1, 2)", DUP);                                    // solo la chiave composta
        t("INSERT INTO bk VALUES (10, 9, 9, 9), (11, 10, 9, 9)", DUP);
        t("INSERT INTO bk VALUES (NULL, 9, 9, 9)", "ERR:");
        t("INSERT INTO bk VALUES (10, NULL, 2, 1), (11, NULL, 2, 2), (12, 4, 2, 3)", "OK:3");   // UNIQUE con NULL
        t("INSERT INTO bk VALUES (13, 4, 3, 1)", DUP);
        t("INSERT INTO bk VALUES (13, 18446744073709551614, 3, 1), (14, 18446744073709551615, 3, 2)", "OK:2");
        t("INSERT INTO bk VALUES (15, 18446744073709551614, 3, 3)", DUP);
        t("INSERT INTO bk VALUES (15, 18446744073709551615, 3, 3)", DUP);
        t("DELETE FROM bk WHERE id = 14", "OK:1");
        t("INSERT INTO bk VALUES (14, 20, 3, 2), (15, 21, 3, 3)", "OK:2");                // richiave dopo DELETE
        t("INSERT INTO bk VALUES (15, 30, 4, 1), (16, 31, 4, 2)", DUP);
        t("BEGIN", "OK:0");
        t("DELETE FROM bk WHERE id = 15", "OK:1");
        t("INSERT INTO bk VALUES (16, 30, 4, 1), (17, 31, 4, 2)", "OK:2");
        t("ROLLBACK", "OK:0");
        t("INSERT INTO bk VALUES (15, 30, 4, 1)", DUP);                                   // tornata col ROLLBACK
        t("INSERT INTO bk VALUES (16, 30, 4, 1), (17, 31, 4, 2)", "OK:2");
        t("UPDATE bk SET id = 100 WHERE id = 17", "OK:1");
        t("INSERT INTO bk VALUES (99, 40, 5, 1), (100, 41, 5, 2)", DUP);
        t("CHECKPOINT", "OK:0");
        char use[128];
        snprintf(use, sizeof(use), "USE %s", db_current_database() ? db_current_database() : "shop");
        db_shutdown();                                                                    // indice pigro dal disco
        if (!db_init("sv_sql_test")) { printf("FAIL: reopen (C3)\n"); return 1; }
        t(use, "OK:0");
        t("INSERT INTO bk VALUES (100, 40, 5, 1), (101, 41, 5, 2)", DUP);
        t("INSERT INTO bk VALUES (-5, 40, 5, 1)", DUP);
        t("INSERT INTO bk VALUES (101, 40, 5, 1), (102, 41, 5, 2)", "OK:2");
        t("SELECT COUNT(*), COUNT(DISTINCT id), MAX(id) FROM bk", "13|13|102");
        t("DROP TABLE bk", "OK:0");
        #undef DUP
    }
    // C3: lunghezza dei token già nota al lexer
    t("CREATE TABLE `lx` (`a` INT, `c` TEXT)", "OK:0");
    t("INSERT INTO `lx` (`a`, `c`) VALUES (TRUE, ''), (FALSE, 'a\\'b''c'), (0b11111, \"q\")", "OK:3");
    t("SELECT `q``r`, c, true, FALSE FROM (SELECT a AS `q``r`, c FROM `lx`) d ORDER BY `q``r`", "0|a'b'c|1|0;1||1|0;31|q|1|0");
    {
        char q[1400], z[601];
        memset(z, 'z', 600); z[600] = '\0';
        for (int n = 510; n <= 513; n++) {                       // attorno ai 512 byte del buffer
            char w[8];
            snprintf(q, sizeof(q), "SELECT LENGTH('%.*s')", n, z);
            snprintf(w, sizeof(w), "%d", n);
            t(q, w);
        }
    }
    t("SELECT true_x, falsey FROM (SELECT 7 AS true_x, 8 AS falsey) d", "7|8");               // iniziano come TRUE/FALSE
    t("SELECT 'a\nb' x y", "ERR:Expected FROM near 'y' at line 2");  // righe dentro il letterale
    t("SELECT 'a''", "ERR:Unterminated string literal");
    t("DROP TABLE `lx`", "OK:0");

    events_test();
    db_shutdown();
    crash_recovery_test();
    if (system("rm -rf sv_sql_test") != 0) { /* nulla */ }
    printf("%s: %d/%d SQL tests passed\n", failed ? "FAIL" : "OK", tests - failed, tests);
    return failed ? 1 : 0;
}
