// BACKUP TO 'cartella' e ripristino: la copia si apre come una cartella di dati normale.
#include "src/bridge/db_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "harness.h"



static char g_err[1100];
static bool ok(const char* sql) {
    QueryResult* r = db_execute(sql);
    bool g = r && r->success;
    snprintf(g_err, sizeof(g_err), "%.1000s", r ? r->error : "null");
    db_result_free(r);
    return g;
}
static long long num(const char* sql) {
    QueryResult* r = db_execute(sql);
    long long v = r && r->success && r->num_rows && !r->rows[0].cells[0].is_null ? atoll(r->rows[0].cells[0].value) : -1;
    if (r && !r->success) snprintf(g_err, sizeof(g_err), "%.1000s", r->error);
    db_result_free(r);
    return v;
}
static bool str(const char* sql, const char* want) {
    QueryResult* r = db_execute(sql);
    bool g = r && r->success && r->num_rows && !r->rows[0].cells[0].is_null && !strcmp(r->rows[0].cells[0].value, want);
    if (r && !r->success) snprintf(g_err, sizeof(g_err), "%.1000s", r->error);
    db_result_free(r);
    return g;
}

#define DIR  "sv_backup_test"
#define DATA DIR "/data"
#define BK1  DIR "/bk1"
#define BK2  DIR "/bk2"
#define BK3  DIR "/bk3"

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    if (system("rm -rf " DIR " && mkdir -p " DATA) != 0) return 1;
    if (!db_init(DATA)) { printf("init failed\n"); return 1; }
    CHECK(ok("CREATE DATABASE shop") && ok("USE shop"), "setup");
    CHECK(ok("CREATE TABLE p (id INT PRIMARY KEY, nome VARCHAR(20), note TEXT)"), "table");
    CHECK(ok("INSERT INTO p VALUES (1, 'pane', NULL), (2, 'latte', NULL)"), "rows");
    char* big = malloc(100000);
    memset(big, 'x', 99990);
    strcpy(big + 99990, "');");
    char* sql = malloc(100100);
    snprintf(sql, 100100, "INSERT INTO p VALUES (3, 'grande', '%s", big);
    CHECK(ok(sql), "large row: %s", g_err);
    CHECK(ok("CREATE VIEW v AS SELECT nome FROM p WHERE id < 3") && ok("CREATE PROCEDURE conta() SELECT COUNT(*) FROM p"), "objects");
    CHECK(ok("CREATE USER anna IDENTIFIED BY 'anna-pass'"), "user");

    CHECK(ok("BEGIN") && !ok("BACKUP TO '" BK1 "'") && strstr(g_err, "transaction") && ok("ROLLBACK"), "no backup inside a transaction");
    CHECK(ok("BACKUP TO '" BK1 "'"), "backup: %s", g_err);
    CHECK(!ok("BACKUP DATABASE TO '" BK1 "'") && strstr(g_err, "already contains"), "existing backup not overwritten");
    CHECK(!ok("BACKUP TO '" DATA "'") && strstr(g_err, "data folder"), "not into the data folder");
    CHECK(!ok("BACKUP TO ''"), "empty folder name");
    // cartelle servite dal server web e cartella dei dati sotto altri nomi (CR-B6)
    CHECK(!ok("BACKUP TO '" DATA "/.'") && strstr(g_err, "data folder"), "data folder written as data/.: %s", g_err);
    CHECK(!ok("BACKUP TO '" DATA "/sub/x'") && strstr(g_err, "data folder"), "not inside the data folder");
    CHECK(system("mkdir -p " DIR "/www/blog && ln -sfn www " DIR "/link") == 0, "web folders");
    db_backup_protect(DIR "/www", true);
    CHECK(!ok("BACKUP TO '" DIR "/www/blog/bk'") && strstr(g_err, "web server"), "not inside a served folder: %s", g_err);
    CHECK(!ok("BACKUP TO '" DIR "/link/new/bk'") && strstr(g_err, "web server"), "not through a symlink to it");
    CHECK(!ok("BACKUP TO '" DIR "/elsewhere/../www/bk'") && strstr(g_err, "Invalid"), "no .. after a missing folder");
    CHECK(!ok("BACKUP TO '" DIR "/www'"), "not the served folder itself");
    CHECK(ok("BACKUP TO '" DIR "/wwwx'"), "a sibling with the same prefix is fine: %s", g_err);
    db_backup_protect(DIR "/www", false);
    CHECK(ok("BACKUP TO '" DIR "/www/blog/bk2'"), "allowed again once the server stops: %s", g_err);
    char gerr[600];
    db_backup_protect(DIR "/www", true);
    CHECK(db_backup(DIR "/www/gui", gerr, sizeof(gerr)), "the GUI backup chooses its folder freely: %s", gerr);
    db_backup_protect(DIR "/www", false);

    // modifiche dopo il backup
    CHECK(ok("DELETE FROM p WHERE id = 1") && ok("DROP VIEW v") && ok("CREATE TABLE dopo (id INT)"), "changes after backup");
    CHECK(num("SELECT COUNT(*) FROM p") == 2, "2 rows now");

    // la copia è una cartella di dati: si apre da sola
    db_shutdown();
    CHECK(db_init(BK1), "open the backup");
    CHECK(ok("USE shop") && num("SELECT COUNT(*) FROM p") == 3, "backup has 3 rows: %s", g_err);
    CHECK(num("SELECT LENGTH(note) FROM p WHERE id = 3") == 99990, "large row in backup");
    CHECK(num("SELECT COUNT(*) FROM v") == 2 && num("CALL conta()") == 3, "view and procedure in backup");
    CHECK(!ok("SELECT * FROM dopo"), "later table not in backup");
    CHECK(db_login("anna", "anna-pass"), "users in backup");
    db_shutdown();

    // ripristino sui dati in uso
    CHECK(db_init(DATA) && ok("USE shop"), "reopen data");
    CHECK(ok("BACKUP TO '" BK2 "'"), "second backup");
    char err[600];
    CHECK(!db_restore(DIR "/nessuno", err, sizeof(err)) && strstr(err, "not a SegVault backup"), "restore from a non-backup: %s", err);
    CHECK(num("SELECT COUNT(*) FROM p") == 2, "nothing changed after failed restore");
    CHECK(db_restore(BK1, err, sizeof(err)), "restore: %s", err);
    CHECK(ok("USE shop") && num("SELECT COUNT(*) FROM p") == 3 && !ok("SELECT * FROM dopo"), "data restored");
    CHECK(num("SELECT COUNT(*) FROM v") == 2, "view restored");
    CHECK(ok("INSERT INTO p VALUES (4, 'nuovo', NULL)") && num("SELECT COUNT(*) FROM p") == 4, "writable after restore");
    // i dati di prima restano in before-restore
    db_shutdown();
    CHECK(db_init(DATA "/before-restore") && ok("USE shop") && num("SELECT COUNT(*) FROM p") == 2, "previous data kept: %s", g_err);
    db_shutdown();
    CHECK(db_init(DATA) && ok("USE shop") && num("SELECT COUNT(*) FROM p") == 4, "restored data survives restart");

    // P4.4: ripristino a un istante (backup + archivio del log)
    CHECK(ok("SET GLOBAL wal_archive = ON"), "archive on: %s", g_err);
    CHECK(!ok("SET GLOBAL wal_archive = FORSE") && strstr(g_err, "ON or OFF"), "bad wal_archive value");
    CHECK(ok("BACKUP TO '" BK3 "'"), "pitr backup: %s", g_err);
    CHECK(ok("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(10))") && ok("INSERT INTO t VALUES (10, 'prima')"), "after backup");
    CHECK(ok("INSERT INTO p VALUES (5, 'dopo', NULL)") && ok("CHECKPOINT"), "checkpoint between");
    time_t s0 = time(NULL);
    while (time(NULL) == s0) { }                          // il secondo dopo l'ultimo commit
    time_t at = time(NULL);
    char when[40];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&at));
    while (time(NULL) == at) { }
    CHECK(ok("INSERT INTO t VALUES (11, 'tardi')") && ok("DELETE FROM p WHERE id = 1"), "after the point in time");
    CHECK(ok("CREATE TABLE tardi (x INT)"), "late table");
    CHECK(!db_restore_at(BK3, "ieri", err, sizeof(err)) && strstr(err, "Invalid point"), "bad time: %s", err);
    CHECK(!db_restore_at(BK3, "2001-01-01 00:00:00", err, sizeof(err)) && strstr(err, "before the backup"), "time before backup: %s", err);
    CHECK(!db_restore_at(BK1, when, err, sizeof(err)) && strstr(err, "does not start at this backup"), "archive not from this backup: %s", err);
    CHECK(system("cp -r " BK3 " " DIR "/bk4 && rm " DIR "/bk4/wal-start.lsn") == 0, "copy without start");
    CHECK(!db_restore_at(DIR "/bk4", when, err, sizeof(err)) && strstr(err, "wal-start"), "backup without start: %s", err);
    CHECK(!db_restore_at(DIR "/nessuno", when, err, sizeof(err)), "not a backup");
    CHECK(num("SELECT COUNT(*) FROM t") == 2, "nothing changed after failed pitr");
    CHECK(db_restore_at(BK3, when, err, sizeof(err)), "pitr: %s", err);
    CHECK(ok("USE shop") && num("SELECT COUNT(*) FROM t") == 1 && num("SELECT COUNT(*) FROM t WHERE id = 10") == 1, "rows up to the point: %s", g_err);
    CHECK(num("SELECT COUNT(*) FROM p") == 5 && num("SELECT COUNT(*) FROM p WHERE id = 1") == 1, "later delete undone: %s", g_err);
    CHECK(!ok("SELECT * FROM tardi"), "later table gone");
    CHECK(num("SELECT COUNT(*) FROM p WHERE id = 5") == 1, "lookup by key after pitr");
    CHECK(ok("INSERT INTO t VALUES (12, 'nuovo')") && num("SELECT COUNT(*) FROM t") == 2, "writable after pitr");
    db_shutdown();
    CHECK(db_init(DATA) && ok("USE shop") && num("SELECT COUNT(*) FROM t") == 2 && num("SELECT COUNT(*) FROM p") == 5, "pitr survives restart: %s", g_err);
    db_shutdown();
    CHECK(db_init(DATA "/before-restore") && ok("USE shop"), "open before pitr: %s", g_err);
    CHECK(num("SELECT COUNT(*) FROM t") == 2 && num("SELECT COUNT(*) FROM t WHERE id = 12") == 0, "data before pitr kept: %s %lld", g_err, (long long)num("SELECT COUNT(*) FROM t"));
    db_shutdown();

    // P4.4: RESTORE da SQL, @@wal_archive, wal_archive_max_mb
    CHECK(db_init(DATA) && ok("USE shop"), "reopen for sql restore: %s", g_err);
    CHECK(ok("SET GLOBAL wal_archive = ON") && str("SELECT @@wal_archive", "ON"), "@@wal_archive: %s", g_err);
    CHECK(num("SELECT @@wal_archive_max_mb") == 1024, "default archive limit");
    CHECK(ok("SET GLOBAL wal_archive_max_mb = 64") && num("SELECT @@wal_archive_max_mb") == 64, "archive limit set: %s", g_err);
    CHECK(!ok("SET GLOBAL wal_archive_max_mb = 0") && strstr(g_err, "megabytes"), "archive limit 0 refused: %s", g_err);
    CHECK(!ok("SET GLOBAL wal_archive_max_mb = molto") && strstr(g_err, "megabytes"), "archive limit not a number: %s", g_err);
    CHECK(num("SELECT @@wal_archive_max_mb") == 64, "bad value leaves the limit");
    CHECK(ok("CREATE USER capo IDENTIFIED BY 'capo-pass'") && ok("GRANT ALL ON *.* TO capo WITH GRANT OPTION"), "admin user");
    CHECK(ok("CREATE USER bob IDENTIFIED BY 'bob-pass'") && ok("GRANT ALL ON shop.* TO bob"), "plain user");
    CHECK(ok("BACKUP TO '" DIR "/bk5'"), "backup for sql restore: %s", g_err);
    CHECK(ok("INSERT INTO t VALUES (13, 'dopo5')"), "row after bk5");
    s0 = time(NULL);
    while (time(NULL) == s0) { }
    at = time(NULL);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&at));
    while (time(NULL) == at) { }
    CHECK(ok("INSERT INTO t VALUES (14, 'tardi5')"), "row after the point");
    db_set_user("bob");
    CHECK(!ok("RESTORE FROM '" DIR "/bk5'") && strstr(g_err, "denied"), "restore is for administrators: %s", g_err);
    CHECK(!ok("SET GLOBAL wal_archive_max_mb = 10") && strstr(g_err, "denied"), "archive limit is for administrators: %s", g_err);
    db_set_user(NULL);
    CHECK(ok("BEGIN") && !ok("RESTORE FROM '" DIR "/bk5'") && strstr(g_err, "transaction") && ok("ROLLBACK"), "no restore inside a transaction: %s", g_err);
    CHECK(!ok("RESTORE FROM '" DIR "/nessuno'") && strstr(g_err, "not a SegVault backup"), "sql restore from a non-backup: %s", g_err);
    CHECK(num("SELECT COUNT(*) FROM t WHERE id >= 13") == 2, "nothing changed after a failed sql restore");
    char until[120];
    snprintf(until, sizeof(until), "RESTORE DATABASE FROM '" DIR "/bk5' UNTIL '%s'", when);
    db_set_user("capo");
    CHECK(ok(until), "sql pitr: %s", g_err);
    CHECK(db_session_user() && !strcmp(db_session_user(), "capo"), "same user after restore");
    CHECK(num("SELECT COUNT(*) FROM t WHERE id = 13") == 1 && num("SELECT COUNT(*) FROM t WHERE id = 14") == 0, "same database, rows up to the point: %s", g_err);
    CHECK(ok("RESTORE FROM '" DIR "/bk5'"), "sql restore: %s", g_err);
    CHECK(num("SELECT COUNT(*) FROM t WHERE id >= 13") == 0, "restored to the backup: %s", g_err);
    CHECK(ok("INSERT INTO t VALUES (15, 'ok')"), "writable after sql restore: %s", g_err);
    db_set_user(NULL);
    db_shutdown();

    free(big);
    free(sql);
    if (system("rm -rf " DIR) != 0) { /* nulla */ }
    printf("%s: %d/%d backup checks passed\n", g_fail ? "FAILED" : "OK", g_tests - g_fail, g_tests);
    return g_fail ? 1 : 0;
}
