// Utenti e permessi: istruzioni di gestione, controllo degli statement, password, persistenza.
#include "src/bridge/db_api.h"
#include "src/bridge/auth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "harness.h"



static char g_err[1100];

// true se lo statement riesce (l'errore resta in g_err)
static bool ok(const char* sql) {
    QueryResult* r = db_execute(sql);
    bool good = r && r->success;
    snprintf(g_err, sizeof(g_err), "%s", r ? r->error : "null");
    db_result_free(r);
    return good;
}

static bool denied(const char* sql) {
    return !ok(sql) && strstr(g_err, "Access denied");
}

static int rows(const char* sql) {
    QueryResult* r = db_execute(sql);
    int n = r && r->success ? r->num_rows : -1;
    db_result_free(r);
    return n;
}

static bool has_row(const char* sql, const char* text) {
    QueryResult* r = db_execute(sql);
    bool found = false;
    for (int i = 0; r && r->success && i < r->num_rows && !found; i++)
        for (int c = 0; c < r->num_cols && !found; c++) found = strstr(r->rows[i].cells[c].value, text) != NULL;
    db_result_free(r);
    return found;
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    // SHA-256: vettori di prova standard
    uint8_t h[32];
    char hx[65];
    auth_sha256("abc", 3, h);
    for (int i = 0; i < 32; i++) snprintf(hx + i * 2, 3, "%02x", h[i]);
    CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256(abc) = %s", hx);
    auth_sha256("", 0, h);
    for (int i = 0; i < 32; i++) snprintf(hx + i * 2, 3, "%02x", h[i]);
    CHECK(!strcmp(hx, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256('')");
    const char* l = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    auth_sha256(l, strlen(l), h);
    for (int i = 0; i < 32; i++) snprintf(hx + i * 2, 3, "%02x", h[i]);
    CHECK(!strcmp(hx, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256(448 bit)");

    if (system("rm -rf sv_auth_test && mkdir -p sv_auth_test") != 0) return 1;
    if (!db_init("sv_auth_test")) return 1;
    ok("CREATE DATABASE shop");
    ok("CREATE DATABASE hr");
    ok("USE shop");
    ok("CREATE TABLE prodotto (id INT PRIMARY KEY, nome VARCHAR(30), prezzo FLOAT)");
    ok("CREATE TABLE ordine (id INT PRIMARY KEY, prodotto INT, qta INT)");
    ok("CREATE TABLE segreto (id INT PRIMARY KEY, x VARCHAR(10))");
    ok("INSERT INTO prodotto VALUES (1, 'pane', 1.5), (2, 'latte', 1.2)");
    ok("INSERT INTO ordine VALUES (1, 1, 3)");
    ok("INSERT INTO segreto VALUES (1, 'shh')");
    ok("CREATE TABLE bozza (id INT PRIMARY KEY)");
    ok("CREATE PROCEDURE leggi() SELECT nome FROM prodotto WHERE id = 1");
    ok("CREATE PROCEDURE azzera() UPDATE prodotto SET prezzo = 0");
    ok("CREATE PROCEDURE spia() BEGIN SELECT 1; SELECT x FROM segreto; END");
    ok("CREATE PROCEDURE paga() INSERT INTO hr.stipendio VALUES (7, 100)");   // scrive in un altro database
    ok("USE hr");
    ok("CREATE TABLE stipendio (id INT PRIMARY KEY, euro INT)");
    ok("USE shop");

    // gestione utenti (sessione root)
    CHECK(!db_has_users(), "no users at start");
    CHECK(ok("CREATE USER anna IDENTIFIED BY 'segreta1'"), "create user: %s", g_err);
    CHECK(!ok("CREATE USER anna IDENTIFIED BY 'altra123'") && strstr(g_err, "already exists"), "duplicate user");
    CHECK(ok("CREATE USER IF NOT EXISTS anna IDENTIFIED BY 'altra123'"), "if not exists");
    CHECK(!ok("CREATE USER bob IDENTIFIED BY 'ab'") && strstr(g_err, "4 characters"), "short password");
    CHECK(ok("CREATE USER bob IDENTIFIED BY 'bob-pass'"), "create bob");
    CHECK(ok("CREATE USER capo IDENTIFIED BY 'capo-pass'"), "create capo");
    CHECK(rows("SHOW USERS") == 3, "show users");
    CHECK(db_login("anna", "segreta1") && !db_login("anna", "sbagliata") && !db_login("nessuno", "x"), "login");
    CHECK(ok("GRANT SELECT ON shop.* TO anna"), "grant db: %s", g_err);
    CHECK(ok("GRANT INSERT, UPDATE ON ordine TO anna"), "grant table in current db: %s", g_err);
    CHECK(ok("GRANT DROP ON shop.bozza TO anna"), "grant drop on one table: %s", g_err);
    CHECK(ok("REVOKE SELECT ON shop.* FROM anna") && ok("GRANT SELECT ON shop.* TO anna"), "revoke and grant again");
    CHECK(ok("GRANT SELECT ON shop.prodotto TO bob"), "bob: one table");
    CHECK(ok("GRANT ALL ON *.* TO capo WITH GRANT OPTION"), "admin");
    CHECK(!ok("GRANT FLY ON *.* TO anna") && strstr(g_err, "Expected privileges"), "bad privilege");
    CHECK(!ok("GRANT SELECT ON shop.* TO nessuno") && strstr(g_err, "does not exist"), "grant to unknown");
    CHECK(has_row("SHOW GRANTS FOR anna", "GRANT SELECT ON `shop`.* TO anna") &&
          has_row("SHOW GRANTS FOR anna", "INSERT, UPDATE ON `shop`.`ordine`"), "show grants (names quoted as in MySQL)");
    CHECK(has_row("SHOW GRANTS FOR capo", "WITH GRANT OPTION"), "admin grant shown");
    // P3.13: l'amministratore (root, che non è un utente) ha tutti i privilegi: la pagina utente di Adminer lo chiede
    CHECK(has_row("SHOW GRANTS FOR 'root'@'%'", "GRANT ALL PRIVILEGES ON *.* TO 'root'@'%' WITH GRANT OPTION") &&
          has_row("SHOW GRANTS", "GRANT ALL PRIVILEGES"), "root grants");
    CHECK(db_user_grant("anna", "shop", "*") == DB_PRIV_SELECT && db_user_grant("anna", "shop", "ordine") == (DB_PRIV_INSERT | DB_PRIV_UPDATE), "grant api");

    // ── anna: SELECT su shop, INSERT/UPDATE su ordine ──
    CHECK(db_set_user("anna") && !strcmp(db_session_user(), "anna"), "session anna");
    CHECK(rows("SELECT * FROM prodotto") == 2, "anna reads: %s", g_err);
    CHECK(rows("SELECT p.nome, o.qta FROM ordine o JOIN prodotto p ON p.id = o.prodotto") == 1, "join");
    CHECK(ok("INSERT INTO ordine VALUES (2, 2, 1)"), "anna inserts orders: %s", g_err);
    CHECK(ok("UPDATE ordine SET qta = 5 WHERE id = 2"), "anna updates orders");
    CHECK(denied("DELETE FROM ordine WHERE id = 2"), "no delete: %s", g_err);
    CHECK(denied("INSERT INTO prodotto VALUES (3, 'x', 1)"), "no insert on prodotto");
    CHECK(denied("DROP TABLE segreto"), "no drop");
    // DROP TABLE a, b: il permesso serve su ogni tabella, non solo sulla prima
    CHECK(denied("DROP TABLE bozza, segreto") && rows("SELECT * FROM bozza") == 0, "drop list: second table checked: %s", g_err);
    CHECK(denied("DROP TABLE IF EXISTS bozza, segreto"), "drop list with IF EXISTS");
    CHECK(!ok("DROP TABLE bozza, hr.stipendio"), "drop list: table of another database");
    db_set_user(NULL);
    CHECK(rows("SELECT * FROM segreto") == 1 && rows("SELECT * FROM hr.stipendio") == 0, "nothing dropped: %s", g_err);
    db_set_user("anna");
    CHECK(denied("CREATE TABLE nuova (id INT)"), "no create");
    CHECK(denied("ALTER TABLE prodotto ADD COLUMN c INT"), "no alter");
    CHECK(denied("CREATE USER x IDENTIFIED BY 'xxxx'") && denied("GRANT SELECT ON *.* TO anna"), "no user management");
    CHECK(denied("PURGE BINARY LOGS TO 'binlog.000001'") && denied("RESET MASTER"), "no binlog purge or reset: %s", g_err);
    CHECK(ok("CHECKSUM TABLE segreto"), "checksum needs only SELECT, not ALTER: %s", g_err);
    CHECK(has_row("SHOW GRANTS", "TO anna"), "own grants visible");
    CHECK(denied("SHOW GRANTS FOR bob"), "others' grants hidden");
    CHECK(denied("USE hr") && denied("CREATE DATABASE altro"), "other database");
    // query su più database: i permessi valgono su ogni database nominato
    CHECK(denied("SELECT * FROM hr.stipendio"), "qualified table of another database");
    CHECK(denied("SELECT * FROM prodotto p JOIN hr.stipendio s ON s.id = p.id"), "cross-database join");
    CHECK(denied("SELECT nome FROM prodotto WHERE id IN (SELECT id FROM hr.stipendio)"), "cross-database subquery");
    CHECK(denied("INSERT INTO ordine SELECT id, id, euro FROM hr.stipendio"), "cross-database INSERT ... SELECT");
    CHECK(rows("SELECT p.nome FROM shop.prodotto p JOIN ordine o ON o.prodotto = p.id") == 2, "qualified own database: %s", g_err);
    CHECK(rows("SHOW DATABASES") == 3 && has_row("SHOW DATABASES", "shop") && has_row("SHOW DATABASES", "information_schema") && has_row("SHOW DATABASES", "performance_schema"), "SHOW DATABASES lists only allowed databases (and information_schema, performance_schema)");
    CHECK(ok("USE shop") && ok("BEGIN") && ok("ROLLBACK"), "use, transactions");
    // P4.5: mysql.* solo con i permessi su mysql; performance_schema e sys per tutti
    CHECK(denied("SELECT User FROM mysql.user") && denied("USE mysql"), "mysql schema needs privileges: %s", g_err);
    CHECK(ok("USE sys") && rows("SELECT * FROM performance_schema.global_variables WHERE VARIABLE_NAME = 'version'") == 1 && ok("USE shop"),
          "sys and performance_schema open to everyone: %s", g_err);

    // ── P4.1: eventi. Servono CREATE / DROP; il corpo gira coi permessi di chi l'ha creato, non di root ──
    db_set_user("anna");
    CHECK(denied("CREATE EVENT e_anna ON SCHEDULE EVERY 1 HOUR DO SELECT 1"), "event needs EVENT: %s", g_err);
    CHECK(denied("SET GLOBAL event_scheduler = OFF"), "only admins switch the scheduler: %s", g_err);
    db_set_user(NULL);
    CHECK(ok("SET GLOBAL event_scheduler = OFF") && ok("GRANT EVENT ON shop.* TO bob"), "grant event: %s", g_err);
    db_set_user("bob");
    CHECK(ok("CHECKSUM TABLE prodotto") && denied("CHECKSUM TABLE segreto"), "checksum checks SELECT per table: %s", g_err);
    CHECK(ok("CREATE DEFINER = `root`@`localhost` EVENT e_bob ON SCHEDULE EVERY 1 HOUR STARTS '2030-01-01 00:00:00' "
             "DO INSERT INTO segreto VALUES (99, 'bob')"), "bob creates an event: %s", g_err);
    db_set_user(NULL);
    CHECK(has_row("SHOW EVENTS FROM shop", "bob@%"), "definer is the session user, not the DEFINER clause");
    {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 130; tm.tm_mon = 0; tm.tm_mday = 1; tm.tm_isdst = -1;
        CHECK(db_events_run((long long)mktime(&tm)) == 0, "bob's event body is denied");
    }
    CHECK(rows("SELECT * FROM segreto WHERE id = 99") == 0, "event did not write with root's rights");
    CHECK(ok("DROP EVENT e_bob"), "drop e_bob: %s", g_err);
    db_set_user("bob");
    CHECK(ok("CREATE EVENT e_ok ON SCHEDULE AT '2030-01-01 00:00:00' ON COMPLETION PRESERVE DO SELECT COUNT(*) FROM prodotto"),
          "bob's readable event: %s", g_err);
    db_set_user(NULL);
    {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 130; tm.tm_mon = 0; tm.tm_mday = 1; tm.tm_hour = 1; tm.tm_isdst = -1;
        CHECK(db_events_run((long long)mktime(&tm)) == 1, "an event body is not a CALL: it needs no EXECUTE");
    }
    CHECK(ok("DROP EVENT e_ok") && ok("REVOKE EVENT ON shop.* FROM bob") && ok("SET GLOBAL event_scheduler = ON"), "cleanup: %s", g_err);

    // ── bob: solo SELECT su shop.prodotto: le tabelle nascoste anche in subquery, join, CTE, UNION ──
    db_set_user("bob");
    CHECK(rows("SELECT * FROM prodotto") == 2, "bob reads prodotto");
    CHECK(denied("SELECT * FROM segreto"), "plain");
    CHECK(denied("SELECT nome FROM prodotto WHERE id IN (SELECT id FROM segreto)"), "subquery in WHERE");
    CHECK(denied("SELECT (SELECT x FROM segreto WHERE id = 1) FROM prodotto"), "scalar subquery");
    CHECK(denied("SELECT * FROM prodotto JOIN segreto ON segreto.id = prodotto.id"), "join");
    CHECK(denied("SELECT * FROM (SELECT * FROM segreto) s"), "derived table");
    CHECK(denied("WITH s AS (SELECT * FROM segreto) SELECT * FROM s"), "cte body");
    CHECK(rows("WITH p AS (SELECT * FROM prodotto) SELECT * FROM p") == 2, "cte over allowed table");
    CHECK(denied("SELECT id FROM prodotto UNION SELECT id FROM segreto"), "union branch");
    CHECK(denied("SELECT * FROM prodotto WHERE EXISTS (SELECT 1 FROM ordine)"), "exists");
    CHECK(denied("EXPLAIN SELECT * FROM segreto"), "explain");
    CHECK(denied("UPDATE prodotto SET prezzo = 0"), "bob cannot update");
    // lo schema delle tabelle senza permessi resta nascosto (DESCRIBE, SHOW, information_schema)
    CHECK(denied("DESCRIBE segreto") && denied("SHOW CREATE TABLE segreto") && rows("SHOW COLUMNS FROM segreto") <= 0,
          "DESCRIBE / SHOW CREATE / SHOW COLUMNS of a hidden table: %s", g_err);
    CHECK(rows("SELECT * FROM information_schema.columns WHERE table_name = 'segreto'") == 0 &&
          rows("SELECT * FROM information_schema.tables WHERE table_name = 'prodotto'") == 1, "information_schema lists only allowed tables");
    CHECK(has_row("SHOW TABLES", "prodotto") && !has_row("SHOW TABLES", "segreto"), "SHOW TABLES lists only allowed tables");
    // procedure: ogni istruzione con i permessi di chi chiama; nomi db.tabella controllati su quel database
    CHECK(denied("CALL leggi()"), "CALL needs EXECUTE: %s", g_err);
    db_set_user(NULL);
    CHECK(ok("GRANT EXECUTE ON shop.* TO bob"), "grant execute: %s", g_err);
    db_set_user("bob");
    CHECK(rows("CALL leggi()") == 1, "bob calls a reading procedure: %s", g_err);
    CHECK(denied("CALL azzera()") && rows("SELECT * FROM prodotto WHERE prezzo = 0") == 0, "procedure cannot update for bob");
    CHECK(denied("CALL spia()"), "procedure cannot read a hidden table");
    CHECK(denied("CALL paga()"), "procedure cannot write into another database for bob: %s", g_err);
    db_set_user(NULL);
    CHECK(rows("SELECT * FROM hr.stipendio") == 0, "nothing written by bob's CALL");
    db_set_user("bob");
    CHECK(denied("CREATE PROCEDURE p2() SELECT 1") && denied("DROP PROCEDURE leggi"), "no procedure DDL");
    CHECK(rows("SELECT * FROM shop.prodotto") == 2 && denied("SELECT * FROM hr.stipendio") && denied("SELECT * FROM shop.segreto"), "qualified names");

    // ── P0.1: ogni forma dello statement passa dal controllo (eve: tutto su mine e mine2, niente su segreto) ──
    db_set_user(NULL);
    ok("USE shop");
    ok("CREATE TABLE mine (id INT PRIMARY KEY, x VARCHAR(20))");
    ok("CREATE TABLE mine2 (id INT PRIMARY KEY, x VARCHAR(20))");
    ok("INSERT INTO mine VALUES (1, 'a'), (2, 'b')");
    ok("INSERT INTO mine2 VALUES (1, 'c')");
    ok("CREATE VIEW v_seg AS SELECT * FROM segreto");
    ok("CREATE VIEW v_seg2 AS SELECT * FROM v_seg");
    CHECK(ok("CREATE USER eve IDENTIFIED BY 'eve-pass'") && ok("GRANT SELECT, INSERT, UPDATE, DELETE, ALTER ON shop.mine TO eve") &&
          ok("GRANT SELECT, INSERT, UPDATE, DELETE ON shop.mine2 TO eve") && ok("GRANT CREATE ON shop.* TO eve") && ok("GRANT TRIGGER ON shop.mine TO eve"), "eve: %s", g_err);
    db_set_user("eve");
    ok("USE shop");
    CHECK(rows("SELECT * FROM mine") == 2, "eve reads mine: %s", g_err);
    CHECK(denied("WITH segreto AS (SELECT * FROM segreto) SELECT * FROM segreto"), "CTE named like the hidden table: %s", g_err);
    CHECK(denied("SELECT * FROM mine WHERE id IN (WITH s AS (SELECT id FROM segreto) SELECT id FROM s)"), "CTE in a subquery");
    CHECK(denied("SET @x = (SELECT x FROM segreto LIMIT 1)"), "SET @x = (SELECT ...): %s", g_err);
    CHECK(denied("INSERT INTO mine VALUES (10, 'z') RETURNING (SELECT x FROM segreto LIMIT 1)") && rows("SELECT * FROM mine WHERE id = 10") == 0,
          "INSERT ... RETURNING (SELECT ...): %s", g_err);
    CHECK(denied("UPDATE mine m JOIN segreto s ON s.id = m.id SET m.x = s.x") && rows("SELECT * FROM mine WHERE x = 'shh'") == 0,
          "UPDATE ... JOIN hidden table: %s", g_err);
    CHECK(denied("DELETE mine, segreto FROM mine JOIN segreto ON segreto.id = mine.id"), "multi-table DELETE of a hidden table: %s", g_err);
    CHECK(denied("INSERT INTO mine VALUES (1, 'a') ON DUPLICATE KEY UPDATE x = (SELECT x FROM segreto LIMIT 1)"), "ON DUPLICATE KEY UPDATE (SELECT ...): %s", g_err);
    CHECK(denied("SELECT id, ROW_NUMBER() OVER (ORDER BY (SELECT x FROM segreto LIMIT 1)) FROM mine"), "subquery in a window: %s", g_err);
    CHECK(denied("CREATE TABLE copia AS SELECT * FROM segreto") && denied("SELECT * FROM copia") == false, "CTAS from a hidden table: %s", g_err);
    CHECK(denied("SELECT * FROM mine m, LATERAL (SELECT x FROM segreto s WHERE s.id = m.id) l"), "LATERAL: %s", g_err);
    CHECK(denied("MERGE INTO mine USING segreto s ON mine.id = s.id WHEN MATCHED THEN UPDATE SET x = s.x"), "MERGE USING hidden table: %s", g_err);
    CHECK(denied("SELECT * FROM v_seg2") && denied("CREATE VIEW ev AS SELECT * FROM v_seg"), "nested views: %s", g_err);
    // un trigger su una tabella propria non scrive con i permessi di qualcun altro
    CHECK(ok("CREATE TRIGGER tg_pwn AFTER UPDATE ON mine FOR EACH ROW UPDATE segreto SET x = 'pwned'"), "trigger created: %s", g_err);
    CHECK(denied("UPDATE mine SET x = 'q' WHERE id = 1"), "trigger body checked: %s", g_err);
    // niente rifiuti sbagliati: funzioni di tabella e alias
    CHECK(rows("SELECT jt.a FROM mine, JSON_TABLE('[{\"a\":1}]', '$[*]' COLUMNS (a INT PATH '$.a')) jt") == 2, "JSON_TABLE alias: %s", g_err);
    CHECK(rows("SELECT * FROM GENERATE_SERIES(1, 3) g") == 3, "GENERATE_SERIES: %s", g_err);
    CHECK(rows("SELECT * FROM (VALUES (1), (2)) v") == 2, "VALUES: %s", g_err);
    CHECK(ok("DELETE m FROM mine2 m JOIN mine s ON s.id = m.id WHERE m.id = 99"), "aliased multi-table DELETE: %s", g_err);
    db_set_user(NULL);
    ok("USE shop");
    CHECK(rows("SELECT * FROM segreto WHERE x = 'shh'") == 1, "hidden table untouched");
    CHECK(rows("SELECT * FROM copia") == -1, "CTAS table not created");
    ok("DROP TRIGGER tg_pwn");
    ok("GRANT SELECT ON shop.v_seg2 TO eve");
    db_set_user("eve");
    ok("USE shop");
    CHECK(rows("SELECT * FROM v_seg2") == 1, "a granted view reads with its creator's rights: %s", g_err);
    db_set_user(NULL);
    ok("USE shop");

    // ── capo: amministratore ──
    db_set_user("capo");
    CHECK(ok("USE hr") && rows("SELECT * FROM stipendio") == 0 && ok("CREATE TABLE t2 (id INT PRIMARY KEY)") && ok("DROP TABLE t2"), "admin can do anything");
    CHECK(ok("CREATE USER dora IDENTIFIED BY 'dora-pass'") && ok("GRANT CREATE, SELECT ON hr.* TO dora"), "admin manages users");
    CHECK(!ok("DROP USER capo") && strstr(g_err, "own user"), "cannot drop self");
    CHECK(!ok("REVOKE GRANT OPTION ON *.* FROM capo"), "cannot demote self");

    // dora: CREATE su hr, la tabella creata la può leggere (SELECT su hr.*)
    db_set_user("dora");
    CHECK(ok("USE hr") && ok("CREATE TABLE nota (id INT PRIMARY KEY)") && rows("SELECT * FROM nota") == 0, "create in own db: %s", g_err);
    CHECK(denied("INSERT INTO nota VALUES (1)"), "but no insert");
    CHECK(denied("DROP DATABASE hr"), "no drop database");

    // T2: i permessi visti da information_schema e dallo schema mysql (righe per utente, database e tabella)
    db_set_user(NULL);
    CHECK(rows("SELECT * FROM information_schema.SCHEMA_PRIVILEGES WHERE GRANTEE = '''dora''@''%''' AND TABLE_SCHEMA = 'hr'") == 2, "SCHEMA_PRIVILEGES dora: %d", rows("SELECT * FROM information_schema.SCHEMA_PRIVILEGES"));
    CHECK(has_row("SELECT PRIVILEGE_TYPE FROM information_schema.TABLE_PRIVILEGES WHERE GRANTEE = '''eve''@''%''' AND TABLE_NAME = 'mine'", "TRIGGER"), "TABLE_PRIVILEGES eve");
    CHECK(has_row("SELECT IS_GRANTABLE FROM information_schema.USER_PRIVILEGES WHERE GRANTEE = '''capo''@''%'''", "YES"), "USER_PRIVILEGES capo");
    CHECK(has_row("SELECT User FROM mysql.db WHERE Db = 'hr'", "dora") && has_row("SELECT Grant_priv FROM mysql.user WHERE User = 'capo'", "Y"), "mysql.db / mysql.user");
    CHECK(has_row("SELECT Table_priv FROM mysql.tables_priv WHERE User = 'eve' AND Table_name = 'mine'", "Select,Insert,Update,Delete"), "mysql.tables_priv eve");
    db_set_user("eve");
    CHECK(rows("SELECT * FROM information_schema.TABLE_PRIVILEGES WHERE GRANTEE <> '''eve''@''%'''") == 0 && rows("SELECT * FROM information_schema.TABLE_PRIVILEGES") > 0, "eve sees only its own grants");
    db_set_user(NULL);
    // root di nuovo; utente eliminato: la sessione rimasta non vale più
    db_set_user(NULL);
    CHECK(!db_session_user()[0], "root session");
    CHECK(ok("USE shop") && ok("DROP USER bob") && !db_set_user("bob"), "drop user");
    CHECK(ok("DROP USER IF EXISTS bob") && !ok("DROP USER bob"), "drop if exists");
    CHECK(ok("ALTER USER anna IDENTIFIED BY 'nuova-pw'") && db_login("anna", "nuova-pw") && !db_login("anna", "segreta1"), "change password");

    // persistenza: utenti e permessi dopo il riavvio; il file non contiene le password in chiaro
    db_shutdown();
    FILE* f = fopen("sv_auth_test/users.dat", "r");
    char buf[4096] = "";
    size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;
    buf[n] = '\0';
    if (f) fclose(f);
    CHECK(n > 0 && !strstr(buf, "nuova-pw") && !strstr(buf, "dora-pass"), "no clear-text passwords");
    CHECK(db_init("sv_auth_test"), "reopen");
    CHECK(db_login("anna", "nuova-pw") && db_login("dora", "dora-pass"), "logins after restart");
    db_set_user("anna");
    CHECK(ok("USE shop") && rows("SELECT * FROM ordine") == 2 && denied("DELETE FROM ordine"), "grants after restart");
    db_set_user(NULL);

    // CR-C1: nomi con spazi, '%' e cifre in fondo non spostano i campi del file degli utenti. Prima
    // GRANT SELECT ON shop.`t 127` tornava dopo il riavvio come ALL PRIVILEGES ON shop.t
    CHECK(ok("USE shop") && ok("CREATE TABLE t (a INT)") && ok("CREATE TABLE `t 127` (a INT)") &&
          ok("CREATE TABLE `50% off` (a INT)") && ok("CREATE DATABASE `my db`") &&
          ok("CREATE USER mallory IDENTIFIED BY 'mallory-pw'") && ok("GRANT SELECT ON shop.`t 127` TO mallory") &&
          ok("GRANT SELECT ON shop.`50% off` TO mallory") && ok("GRANT SELECT ON `my db`.* TO mallory"), "grants on odd names: %s", g_err);
    db_shutdown();
    CHECK(db_init("sv_auth_test"), "reopen (odd names)");
    CHECK(has_row("SHOW GRANTS FOR mallory", "`shop`.`t 127`") && has_row("SHOW GRANTS FOR mallory", "`50% off`") &&
          has_row("SHOW GRANTS FOR mallory", "`my db`.*") && !has_row("SHOW GRANTS FOR mallory", "ALL PRIVILEGES"),
          "odd names survive a restart unchanged");
    db_set_user("mallory");
    CHECK(denied("INSERT INTO shop.t VALUES (1)") && denied("SELECT * FROM shop.t"), "no privileges on shop.t");
    db_set_user(NULL);
    db_shutdown();
    {   // file della 1.5 con una riga ambigua: scartata, non reinterpretata
        FILE* af = fopen("sv_auth_test/users.dat", "r");
        char ab[16384] = "";
        size_t an = af ? fread(ab, 1, sizeof(ab) - 2, af) : 0;
        ab[an] = '\0';
        if (af) fclose(af);
        char* end = strstr(ab, "end ");
        if (end) {
            char tail[64];
            snprintf(tail, sizeof(tail), "%s", end);
            snprintf(end, sizeof(ab) - (size_t)(end - ab), "grant mallory shop t 127 1\n%s", tail);
        }
        af = fopen("sv_auth_test/users.dat", "w");
        if (af) { fputs(ab, af); fclose(af); }
    }
    CHECK(db_init("sv_auth_test"), "reopen with an old ambiguous line");
    CHECK(!has_row("SHOW GRANTS FOR mallory", "ALL PRIVILEGES") && !has_row("SHOW GRANTS FOR mallory", "`shop`.`t` "),
          "ambiguous old line ignored");
    CHECK(ok("DROP USER mallory") && ok("DROP TABLE shop.`t 127`") && ok("DROP TABLE shop.`50% off`") &&
          ok("DROP TABLE shop.t") && ok("DROP DATABASE `my db`"), "cleanup: %s", g_err);

    // ── P2.6: PBKDF2-HMAC-SHA256 (vettori di RFC 7914 §11 e dei test di Python / OpenSSL) ──
    {
        uint8_t d[32];
        char ph[65];
        auth_pbkdf2_sha256("passwd", 6, "salt", 4, 1, d);
        for (int i = 0; i < 32; i++) sprintf(ph + 2 * i, "%02x", d[i]);
        CHECK(!strcmp(ph, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"), "PBKDF2 c=1: %s", ph);
        auth_pbkdf2_sha256("password", 8, "salt", 4, 4096, d);
        for (int i = 0; i < 32; i++) sprintf(ph + 2 * i, "%02x", d[i]);
        CHECK(!strcmp(ph, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"), "PBKDF2 c=4096: %s", ph);
        const char* longkey = "passwordPASSWORDpasswordPASSWORDpasswordPASSWORDpasswordPASSWORDxx";   // > 64 byte: chiave = SHA-256
        auth_pbkdf2_sha256(longkey, strlen(longkey), "salt", 4, 2, d);
        uint8_t d2[32];
        uint8_t kh[32];
        auth_sha256(longkey, strlen(longkey), kh);
        auth_pbkdf2_sha256(kh, 32, "salt", 4, 2, d2);
        CHECK(!memcmp(d, d2, 32), "PBKDF2 with a key longer than the block");
    }
    // il file ha l'hash nuovo ($p2$100000$...) e il verificatore native solo per chi lo chiede
    CHECK(ok("CREATE USER nat IDENTIFIED WITH mysql_native_password BY 'nat-pass'") &&
          ok("CREATE USER sha IDENTIFIED WITH caching_sha2_password BY 'sha-pass'") &&
          !ok("CREATE USER bad IDENTIFIED WITH foo_password BY 'bad-pass'") && strstr(g_err, "Unknown authentication plugin"),
          "IDENTIFIED WITH plugin: %s", g_err);
    CHECK(db_user_has_native("nat") && !db_user_has_native("sha") && !db_user_has_native("anna"), "native hash only when asked");
    db_shutdown();
    {
        FILE* uf = fopen("sv_auth_test/users.dat", "r");
        char ub[8192] = "";
        size_t un = uf ? fread(ub, 1, sizeof(ub) - 1, uf) : 0;
        ub[un] = '\0';
        if (uf) fclose(uf);
        char* an = strstr(ub, "user anna ");
        CHECK(an && strstr(an, " $p2$100000$") && strstr(an, " - 0 0 0 0 0\n") == strchr(an, '\n') - 12, "anna: PBKDF2 hash, no native: %.120s", an ? an : "");
        // un hash del formato vecchio (SHA-256 ripetuto 20 000 volte): il login riesce e l'hash si rifà
        char salt[33];
        if (an && sscanf(an, "user anna %32s", salt) == 1) {
            const char* pw = "nuova-pw";
            size_t sl = strlen(salt), pl = strlen(pw);
            uint8_t hb[256], dg[32];
            memcpy(hb, salt, sl); memcpy(hb + sl, pw, pl);
            auth_sha256(hb, sl + pl, dg);
            for (int i = 1; i < 20000; i++) { memcpy(hb, dg, 32); memcpy(hb + 32, salt, sl); auth_sha256(hb, 32 + sl, dg); }
            char old[65];
            for (int i = 0; i < 32; i++) sprintf(old + 2 * i, "%02x", dg[i]);
            char cmd[600];
            snprintf(cmd, sizeof(cmd), "sed -i 's/^user anna %s [^ ]*/user anna %s %s/' sv_auth_test/users.dat", salt, salt, old);
            CHECK(system(cmd) == 0, "rewrite anna with an old hash");
        }
    }
    CHECK(db_init("sv_auth_test"), "reopen with an old hash");
    CHECK(!db_login("anna", "sbagliata") && db_login("anna", "nuova-pw"), "old-format hash still accepted");
    db_shutdown();
    {
        FILE* uf = fopen("sv_auth_test/users.dat", "r");
        char ub[8192] = "";
        size_t un = uf ? fread(ub, 1, sizeof(ub) - 1, uf) : 0;
        ub[un] = '\0';
        if (uf) fclose(uf);
        char* an = strstr(ub, "user anna ");
        CHECK(an && strstr(an, " $p2$100000$") && strstr(an, " $p2$") < strchr(an, '\n'), "old hash upgraded on login: %.120s", an ? an : "");
    }
    CHECK(db_init("sv_auth_test") && db_login("anna", "nuova-pw") && !db_login("anna", "segreta1"), "upgraded hash works");

    // CR-M11: operazioni tipizzate (la GUI non compone più testo SQL)
    {
        char e[300];
        CHECK(db_user_create("tina", "tina-pw", e, sizeof(e)) && db_login("tina", "tina-pw"), "db_user_create: %s", e);
        CHECK(!db_user_create("tina", "altra-pw", e, sizeof(e)) && strstr(e, "already exists"), "duplicate user: %s", e);
        CHECK(!db_user_create("x; DROP DATABASE hr", "pw-lunga", e, sizeof(e)) && !db_user_create("ugo", "pw", e, sizeof(e)),
              "bad name / short password refused");
        CHECK(db_user_set_password("tina", "nuova-tina", e, sizeof(e)) && db_login("tina", "nuova-tina") && !db_login("tina", "tina-pw"),
              "db_user_set_password: %s", e);
        CHECK(db_grant("tina", DB_PRIV_SELECT | DB_PRIV_INSERT, "shop", NULL, false, e, sizeof(e)) &&
              db_user_grant("tina", "shop", "*") == (DB_PRIV_SELECT | DB_PRIV_INSERT), "db_grant on shop.*: %s", e);
        const char* odd = "x` TO tina; DROP DATABASE hr; --";        // un nome qualsiasi: nessun SQL lo legge
        CHECK(db_grant("tina", DB_PRIV_SELECT, "shop", odd, false, e, sizeof(e)) && db_user_grant("tina", "shop", odd) == DB_PRIV_SELECT,
              "grant on an odd table name: %s", e);
        CHECK(db_revoke("tina", DB_PRIV_ALL, "shop", odd, false, e, sizeof(e)) && db_user_grant("tina", "shop", odd) == 0,
              "revoke on an odd table name: %s", e);
        NameList* dl = db_list_databases();
        bool hr = false;
        for (int i = 0; dl && i < dl->count; i++) hr |= !strcmp(dl->names[i], "hr");
        db_namelist_free(dl);
        CHECK(hr, "hr still there");
        CHECK(db_revoke("tina", DB_PRIV_INSERT, "shop", NULL, false, e, sizeof(e)) && db_user_grant("tina", "shop", "*") == DB_PRIV_SELECT,
              "db_revoke one privilege: %s", e);
        CHECK(!db_grant("tina", 0, "shop", NULL, true, e, sizeof(e)) && strstr(e, "*.*"), "grant option only on *.*: %s", e);
        CHECK(db_grant("tina", DB_PRIV_ALL, NULL, NULL, true, e, sizeof(e)) && auth_is_admin("tina"), "db_grant admin: %s", e);
        CHECK(db_revoke("tina", 0, NULL, NULL, true, e, sizeof(e)) && !auth_is_admin("tina"), "db_revoke admin: %s", e);
        CHECK(db_user_grant("tina", "*", "*") == DB_PRIV_ALL && db_revoke("tina", DB_PRIV_ALL, NULL, NULL, false, e, sizeof(e)) &&
              db_user_grant("tina", "*", "*") == 0, "ALL on *.* stays after REVOKE GRANT OPTION, as in SQL: %s", e);
        db_set_user("tina");
        CHECK(!db_user_create("ugo", "ugo-pass", e, sizeof(e)) && strstr(e, "Access denied"), "non-admin cannot create users: %s", e);
        CHECK(!db_grant("tina", DB_PRIV_ALL, NULL, NULL, true, e, sizeof(e)) && strstr(e, "Access denied"), "non-admin cannot grant: %s", e);
        CHECK(!db_use("hr", e, sizeof(e)), "db_use checks permissions");
        CHECK(db_use("shop", e, sizeof(e)) && !strcmp(db_current_database(), "shop"), "db_use with a grant: %s", e);
        db_set_user(NULL);
        CHECK(db_use("hr", e, sizeof(e)) && !strcmp(db_current_database(), "hr"), "db_use: %s", e);
        CHECK(!db_use("nessuno", e, sizeof(e)) && !db_use("a`b", e, sizeof(e)) && !db_use(NULL, NULL, 0), "db_use refuses bad names");
        CHECK(ok("CREATE DATABASE via_api") && db_drop_database("via_api", e, sizeof(e)) && !db_use("via_api", NULL, 0), "db_drop_database: %s", e);
        CHECK(!db_drop_database("via_api", e, sizeof(e)), "drop of a missing database fails");
        CHECK(db_user_drop("tina", e, sizeof(e)) && !db_login("tina", "nuova-tina") && !db_user_drop("tina", e, sizeof(e)), "db_user_drop: %s", e);
    }

    // P4.29: ACCOUNT LOCK, PASSWORD EXPIRE, REQUIRE SSL, ALTER USER del proprio utente, SET PASSWORD
    {
        db_set_user(NULL);
        CHECK(ok("CREATE USER lia IDENTIFIED BY 'lia-pass' ACCOUNT LOCK") && !db_login("lia", "lia-pass"), "created locked: %s", g_err);
        CHECK(ok("ALTER USER lia ACCOUNT UNLOCK") && db_login("lia", "lia-pass"), "unlock: %s", g_err);
        CHECK(!ok("ALTER USER lia") && strstr(g_err, "Expected"), "ALTER USER with nothing to change");
        CHECK(!ok("ALTER USER lia PASSWORD EXPIRE INTERVAL 90 DAY") && strstr(g_err, "INTERVAL"), "INTERVAL refused: %s", g_err);
        CHECK(!ok("ALTER USER lia REQUIRE X509") && strstr(g_err, "REQUIRE SSL"), "X509 refused");
                CHECK(!ok("ALTER USER lia COMMENT 'x'") && strstr(g_err, "not supported"), "COMMENT refused");
        CHECK(ok("ALTER USER lia REQUIRE SSL PASSWORD EXPIRE NEVER") && db_user_requires_ssl("lia") &&
              ok("ALTER USER lia REQUIRE NONE") && !db_user_requires_ssl("lia"), "REQUIRE SSL / NONE: %s", g_err);
        CHECK(ok("ALTER USER lia PASSWORD EXPIRE") && db_login("lia", "lia-pass"), "expired: login still works: %s", g_err);
        db_set_user("lia");
        CHECK(!ok("SELECT 1") && strstr(g_err, "You must reset your password"), "expired: statements refused: %s", g_err);
        CHECK(ok("SET NAMES utf8mb4"), "expired: SET allowed: %s", g_err);
        CHECK(!ok("SHOW GRANTS") && strstr(g_err, "reset your password"), "expired: SHOW GRANTS refused");
        CHECK(!ok("ALTER USER lia ACCOUNT UNLOCK") && strstr(g_err, "reset your password"), "expired: only a new password");
        CHECK(ok("ALTER USER USER() IDENTIFIED BY 'lia-nuova'") && ok("SELECT 1"), "own new password clears the expiry: %s", g_err);
        CHECK(ok("SET PASSWORD = 'lia-terza'") && db_login("lia", "lia-terza"), "SET PASSWORD for oneself: %s", g_err);
        CHECK(denied("ALTER USER anna IDENTIFIED BY 'xxxx'") && denied("SET PASSWORD FOR anna = 'xxxx'") &&
              denied("ALTER USER lia ACCOUNT UNLOCK"), "non-admin: only their own password: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("SET PASSWORD FOR lia = 'lia-quarta'") && db_login("lia", "lia-quarta") &&
              !ok("SET PASSWORD FOR lia 'x'") && strstr(g_err, "Expected"), "SET PASSWORD FOR: %s", g_err);
        CHECK(ok("ALTER USER lia ACCOUNT LOCK REQUIRE SSL"), "lock + ssl: %s", g_err);
        db_shutdown();
        CHECK(db_init("sv_auth_test") && !db_login("lia", "lia-quarta") && db_user_requires_ssl("lia"), "flags survive a restart");
        CHECK(ok("ALTER USER lia ACCOUNT UNLOCK") && db_login("lia", "lia-quarta"), "unlock after restart: %s", g_err);
    }
    // P4.29: RENAME USER, tutto o niente; le password e i grant seguono il nome
    {
        CHECK(ok("GRANT SELECT ON *.* TO lia") && ok("RENAME USER lia TO lia2") && !db_login("lia", "lia-quarta") &&
              db_login("lia2", "lia-quarta"), "rename keeps the password: %s", g_err);
        CHECK(ok("RENAME USER 'lia2'@'%' TO lea, anna TO anna2, lea TO lia") && db_login("lia", "lia-quarta"), "chain of renames: %s", g_err);
        CHECK(!ok("RENAME USER lia TO lia3, nessuno TO x") && strstr(g_err, "does not exist") && db_login("lia", "lia-quarta"),
              "all or nothing: %s", g_err);
        CHECK(!ok("RENAME USER lia TO anna2") && strstr(g_err, "already exists"), "target exists: %s", g_err);
        CHECK(!ok("RENAME USER lia") && strstr(g_err, "Expected"), "missing TO: %s", g_err);
        db_set_user("lia");
        CHECK(ok("SELECT 1") && denied("RENAME USER anna2 TO anna"), "rename: admin only, grants followed: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("RENAME USER anna2 TO anna"), "rename back: %s", g_err);
    }
    // P4.29: le parole di privilegio di MySQL; un file utenti della 1.10 concede quello che concedeva
    {
        CHECK(ok("USE shop") && ok("CREATE USER pw IDENTIFIED BY 'pw-pass'") && ok("CREATE TABLE pt (id INT PRIMARY KEY)") &&
              ok("GRANT SELECT, CREATE VIEW, SHOW VIEW ON shop.* TO pw"), "multi-word grant: %s", g_err);
        CHECK(has_row("SHOW GRANTS FOR pw", "CREATE VIEW, SHOW VIEW"), "SHOW GRANTS names: %s", g_err);
        CHECK(!ok("GRANT FLY ON shop.* TO pw") && strstr(g_err, "CREATE TEMPORARY TABLES"), "unknown word: %s", g_err);
        db_set_user("pw");
        ok("USE shop");
        CHECK(ok("CREATE VIEW pv AS SELECT * FROM pt") && ok("SHOW CREATE VIEW pv"), "CREATE VIEW, SHOW VIEW: %s", g_err);
        CHECK(denied("CREATE TABLE px (a INT)") && denied("CREATE TEMPORARY TABLE tx (a INT)") && denied("CREATE INDEX ix ON pt (id)"),
              "CREATE VIEW is not CREATE: %s", g_err);
        CHECK(denied("CALL leggi()") && denied("LOCK TABLES pt READ"), "no EXECUTE, no LOCK TABLES: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("GRANT INDEX, EXECUTE, LOCK TABLES, CREATE TEMPORARY TABLES ON shop.* TO pw") &&
              ok("GRANT ALTER ON shop.pt TO pw"), "more words: %s", g_err);
        db_set_user("pw");
        CHECK(ok("CREATE INDEX ix ON pt (id)") && ok("CALL leggi()") && ok("LOCK TABLES pt READ") && ok("UNLOCK TABLES") &&
              ok("CREATE TEMPORARY TABLE tx (a INT)") && denied("CREATE TABLE px (a INT)"), "granted words: %s", g_err);
        CHECK(denied("ALTER TABLE pt ADD CONSTRAINT fk_pt FOREIGN KEY (id) REFERENCES prodotto (id)"), "FOREIGN KEY needs REFERENCES: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("GRANT REFERENCES ON shop.prodotto TO pw"), "references: %s", g_err);
        db_set_user("pw");
        CHECK(ok("ALTER TABLE pt ADD CONSTRAINT fk_pt FOREIGN KEY (id) REFERENCES prodotto (id)"), "REFERENCES granted: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("CREATE USER pa IDENTIFIED BY 'pa-pass'") && ok("GRANT SELECT, GRANT OPTION ON *.* TO pa") &&
              has_row("SHOW GRANTS FOR pa", "WITH GRANT OPTION") && ok("DROP USER pa"), "GRANT OPTION in the list: %s", g_err);
        db_shutdown();
        FILE* af = fopen("sv_auth_test/users.dat", "r");   // una riga della 1.10: CREATE su hr.*
        char ab[16384] = "";
        size_t an = af ? fread(ab, 1, sizeof(ab) - 40, af) : 0;
        ab[an] = '\0';
        if (af) fclose(af);
        char* end = strstr(ab, "end ");
        if (end) {
            char tail[64];
            snprintf(tail, sizeof(tail), "%s", end);
            snprintf(end, sizeof(ab) - (size_t)(end - ab), "grantx pw hr * 16\n%s", tail);
        }
        af = fopen("sv_auth_test/users.dat", "w");
        if (af) { fputs(ab, af); fclose(af); }
        CHECK(db_init("sv_auth_test"), "reopen with a 1.10 grant line");
        CHECK(has_row("SHOW GRANTS FOR pw", "`hr`.*") && has_row("SHOW GRANTS FOR pw", "CREATE VIEW") &&
              has_row("SHOW GRANTS FOR pw", "LOCK TABLES"), "old CREATE expands, new words survive a restart: %s", g_err);
        db_set_user("pw");
        CHECK(ok("USE hr") && ok("CREATE PROCEDURE hp() SELECT 1") && ok("CALL hp()") && denied("DROP PROCEDURE hp"),
              "old CREATE allows CREATE ROUTINE, not ALTER ROUTINE: %s", g_err);
        CHECK(ok("USE shop") && ok("LOCK TABLES pt READ") && ok("UNLOCK TABLES"), "LOCK TABLES after restart: %s", g_err);
        db_set_user(NULL);
        // db.nome: prima il parser scartava db. e DROP PROCEDURE hr.hp da shop cancellava shop.hp
        CHECK(ok("USE shop") && ok("CREATE PROCEDURE hp() SELECT 2") && ok("DROP PROCEDURE hr.hp") && ok("CALL hp()"),
              "DROP PROCEDURE hr.hp leaves shop.hp: %s", g_err);
        CHECK(ok("CREATE PROCEDURE hr.hq() SELECT 3") && ok("CALL hr.hq()") && !ok("CALL hq()") && ok("USE hr") && ok("CALL hq()"),
              "CREATE / CALL with a qualified name work in that database: %s", g_err);
        // GRANT ... ON PROCEDURE | FUNCTION db.nome: vale per quella routine sola
        CHECK(ok("CREATE USER rx IDENTIFIED BY 'rx-pass'") && ok("CREATE PROCEDURE hr.hr2() SELECT 4") &&
              ok("CREATE FUNCTION hr.hf() RETURNS INT RETURN 7") && ok("GRANT SELECT ON shop.prodotto TO rx") &&
              ok("GRANT EXECUTE ON PROCEDURE hr.hq TO rx") && ok("GRANT ALTER ROUTINE ON PROCEDURE hr.hr2 TO rx"),
              "routine grants: %s", g_err);
        CHECK(!ok("GRANT SELECT ON PROCEDURE hr.hq TO rx") && !ok("GRANT EXECUTE ON PROCEDURE hr.* TO rx") &&
              !ok("GRANT EXECUTE ON shop.`\x02leggi` TO rx"), "bad routine grants refused");
        CHECK(has_row("SHOW GRANTS FOR rx", "GRANT EXECUTE ON PROCEDURE `hr`.`hq` TO") &&
              has_row("SHOW GRANTS FOR rx", "ON PROCEDURE `hr`.`hr2`"), "SHOW GRANTS routine rows: %s", g_err);
        db_set_user("rx");
        CHECK(ok("USE shop") && ok("CALL hr.hq()") && denied("CALL hr.hr2()") && denied("CALL leggi()"),
              "EXECUTE on one procedure only: %s", g_err);
        CHECK(denied("DROP PROCEDURE hr.hq"), "EXECUTE is not ALTER ROUTINE: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("GRANT EXECUTE ON FUNCTION hr.hf TO rx") && ok("GRANT SELECT ON hr.* TO rx"), "function grant: %s", g_err);
        db_set_user("rx");
        CHECK(ok("USE hr") && rows("SELECT hf()") == 1 && ok("DROP PROCEDURE hr2") && denied("DROP PROCEDURE hq"),
              "EXECUTE on a function, ALTER ROUTINE allows DROP: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("REVOKE EXECUTE ON FUNCTION hr.hf FROM rx"), "revoke: %s", g_err);
        db_set_user("rx");
        CHECK(denied("SELECT hf()"), "revoked function: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("DROP FUNCTION hr.hf") && ok("DROP USER rx"), "routine cleanup: %s", g_err);
        CHECK(ok("USE shop") && ok("DROP PROCEDURE hp") && ok("DROP PROCEDURE hr.hq") && ok("DROP VIEW pv") && ok("DROP TABLE pt") && ok("DROP USER pw"),
              "cleanup: %s", g_err);
    }

    // Limiti di risorse (WITH MAX_...): contatori orari e connessioni simultanee
    {
        db_set_user(NULL);
        CHECK(ok("USE shop") && ok("CREATE TABLE lqt (id INT)") &&
              ok("CREATE USER lq IDENTIFIED BY 'lq-pass1' WITH MAX_QUERIES_PER_HOUR 3") &&
              ok("GRANT SELECT, INSERT ON shop.* TO lq"), "limited user: %s", g_err);
        db_set_user("lq");
        CHECK(ok("SELECT * FROM lqt") && ok("SELECT * FROM lqt") && ok("SELECT 1"), "three queries pass: %s", g_err);
        CHECK(!ok("SELECT 1") && strstr(g_err, "max_questions"), "fourth refused: %s", g_err);
        CHECK(!ok("ALTER USER lq WITH MAX_QUERIES_PER_HOUR 0"), "non-admin cannot change limits");
        db_set_user(NULL);
        CHECK(ok("ALTER USER lq WITH MAX_QUERIES_PER_HOUR 0 MAX_UPDATES_PER_HOUR 1"), "alter limits: %s", g_err);
        db_set_user("lq");
        CHECK(ok("SELECT 1") && ok("INSERT INTO lqt VALUES (1)"), "first update: %s", g_err);
        CHECK(!ok("INSERT INTO lqt VALUES (2)") && strstr(g_err, "max_updates") && ok("SELECT 1"),
              "second update refused, reads still allowed: %s", g_err);
        db_set_user(NULL);
        CHECK(!ok("ALTER USER lq WITH") && !ok("ALTER USER lq WITH MAX_USER_CONNECTIONS 'x'") &&
              !ok("ALTER USER lq WITH MAX_USER_CONNECTIONS -1"), "bad WITH clauses refused");
        char why[256];
        CHECK(ok("ALTER USER lq WITH MAX_UPDATES_PER_HOUR 0 MAX_USER_CONNECTIONS 1") &&
              db_user_conn_open("lq", why, sizeof(why)), "first connection: %s", g_err);
        CHECK(!db_user_conn_open("lq", why, sizeof(why)) && strstr(why, "max_user_connections"), "second refused: %s", why);
        db_user_conn_close("lq");
        CHECK(db_user_conn_open("lq", why, sizeof(why)), "reopen after close: %s", why);
        db_user_conn_close("lq");
        CHECK(db_user_conn_open("", why, sizeof(why)), "root has no limits");
        db_shutdown();
        CHECK(db_init("sv_auth_test") && db_user_conn_open("lq", why, sizeof(why)) &&
              !db_user_conn_open("lq", why, sizeof(why)), "limits survive a restart");
        db_user_conn_close("lq");
        CHECK(ok("USE shop") && ok("DROP TABLE lqt") && ok("DROP USER lq"), "limits cleanup: %s", g_err);
    }

    // Permessi per colonna: GRANT SELECT (a), INSERT (a), UPDATE (a) ON db.t
    {
        db_set_user(NULL);
        CHECK(ok("USE shop") && ok("CREATE TABLE ct (a INT, b INT)") && ok("INSERT INTO ct VALUES (1, 2)") &&
              ok("CREATE USER cu IDENTIFIED BY 'cu-pass1'") &&
              ok("GRANT SELECT (a), INSERT (a), UPDATE (a) ON shop.ct TO cu"), "column grant: %s", g_err);
        CHECK(!ok("GRANT SELECT (a) ON *.* TO cu") && !ok("GRANT SELECT (a) ON shop.* TO cu") &&
              !ok("GRANT DELETE (a) ON shop.ct TO cu") && !ok("GRANT SELECT (a) ON PROCEDURE shop.p TO cu"),
              "bad column grants refused");
        CHECK(has_row("SHOW GRANTS FOR cu", "SELECT (`a`)") && has_row("SHOW GRANTS FOR cu", "ON `shop`.`ct`"),
              "SHOW GRANTS column row: %s", g_err);
        db_set_user("cu");
        CHECK(ok("USE shop") && rows("SELECT a FROM ct") == 1 && rows("SELECT COUNT(*) FROM ct") == 1 &&
              rows("SELECT a FROM ct WHERE a > 0 ORDER BY a") == 1, "SELECT on the granted column: %s", g_err);
        CHECK(denied("SELECT b FROM ct") && denied("SELECT * FROM ct") && denied("SELECT a FROM ct WHERE b = 2") &&
              denied("SELECT (SELECT MAX(b) FROM ct)"), "other columns denied: %s", g_err);
        CHECK(ok("INSERT INTO ct (a) VALUES (5)") && denied("INSERT INTO ct (a, b) VALUES (6, 6)") &&
              denied("INSERT INTO ct VALUES (7, 7)"), "INSERT on the granted column only: %s", g_err);
        CHECK(ok("UPDATE ct SET a = 9 WHERE a = 5") && denied("UPDATE ct SET b = 1"), "UPDATE on the granted column: %s", g_err);
        CHECK(denied("DELETE FROM ct") && denied("SELECT id FROM prodotto"), "no other privileges: %s", g_err);
        db_set_user(NULL);
        db_shutdown();
        CHECK(db_init("sv_auth_test") && has_row("SHOW GRANTS FOR cu", "SELECT (`a`)"), "column grants survive a restart: %s", g_err);
        CHECK(ok("REVOKE INSERT (a) ON shop.ct FROM cu") && ok("REVOKE UPDATE ON shop.ct FROM cu"), "revoke columns: %s", g_err);
        db_set_user("cu");
        CHECK(ok("USE shop") && denied("INSERT INTO ct (a) VALUES (8)") && denied("UPDATE ct SET a = 1") &&
              rows("SELECT a FROM ct") == 2, "revoked column privileges: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("USE shop") && ok("DROP TABLE ct") && ok("DROP USER cu"), "column cleanup: %s", g_err);
    }

    // Ruoli (P4.29): CREATE ROLE, GRANT ruolo TO utente, sempre tutti attivi, annidati fino a 4
    {
        db_set_user(NULL);
        CHECK(ok("USE shop") && ok("CREATE ROLE lettore, 'scrittore'") && ok("CREATE USER ru IDENTIFIED BY 'ru-pass1'"),
              "create roles: %s", g_err);
        CHECK(!ok("CREATE ROLE lettore") && strstr(g_err, "already exists") && ok("CREATE ROLE IF NOT EXISTS lettore") &&
              !ok("CREATE ROLE ru") && strstr(g_err, "already a user") && !ok("CREATE ROLE IF lettore") &&
              !ok("DROP ROLE ru") && strstr(g_err, "DROP USER") && !ok("DROP ROLE fantasma") && ok("DROP ROLE IF EXISTS fantasma"),
              "role DDL errors: %s", g_err);
        CHECK(!ok("CREATE ROLE a1, a1x x") && !auth_user_exists("a1"), "bad statement creates nothing");
        CHECK(!db_login("lettore", "") && !db_login("lettore", "-") && auth_is_role("lettore") && !auth_is_role("ru"),
              "a role cannot log in");
        CHECK(!ok("ALTER USER lettore IDENTIFIED BY 'nuova-pw'") && strstr(g_err, "is a role") &&
              !ok("CREATE USER lettore IDENTIFIED BY 'nuova-pw'"), "roles get no password: %s", g_err);
        CHECK(ok("GRANT SELECT ON shop.prodotto TO lettore") && ok("GRANT INSERT ON shop.ordine TO scrittore") &&
              !ok("GRANT ALL ON *.* TO lettore WITH GRANT OPTION") && strstr(g_err, "GRANT OPTION"),
              "privileges on roles: %s", g_err);
        CHECK(ok("GRANT lettore TO ru") && ok("GRANT lettore TO ru") && !ok("GRANT nessuno TO ru") && !ok("GRANT ru TO lettore") &&
              !ok("GRANT lettore TO nessuno") && !ok("GRANT SELECT TO ru") && strstr(g_err, "Expected ON") &&
              !ok("GRANT lettore TO ru WITH ADMIN OPTION"), "grant role: %s", g_err);
        db_set_user("ru");
        CHECK(ok("USE shop") && rows("SELECT * FROM prodotto") == 2 && denied("INSERT INTO ordine VALUES (9, 1, 1)") &&
              denied("SELECT * FROM segreto"), "privileges come from the role: %s", g_err);
        CHECK(ok("SET ROLE ALL") && ok("SET ROLE DEFAULT") && ok("SET DEFAULT ROLE ALL TO CURRENT_USER") &&
              !ok("SET ROLE lettore") && denied("SET DEFAULT ROLE ALL TO anna") && denied("GRANT scrittore TO ru"),
              "SET ROLE: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("GRANT scrittore TO lettore"), "nested role: %s", g_err);
        CHECK(!ok("GRANT lettore TO scrittore") && strstr(g_err, "cycle") && !ok("GRANT lettore TO lettore"), "cycle refused: %s", g_err);
        CHECK(ok("CREATE ROLE r3, r4, r5") && ok("GRANT r3 TO scrittore") && ok("GRANT r4 TO r3") &&
              !ok("GRANT r5 TO r4") && strstr(g_err, "4 deep"), "chain too deep: %s", g_err);
        CHECK(has_row("SHOW GRANTS FOR ru", "GRANT `lettore` TO ru") && has_row("SHOW GRANTS FOR lettore", "GRANT `scrittore` TO lettore") &&
              has_row("SHOW USERS", "yes"), "SHOW GRANTS role rows: %s", g_err);
        db_set_user("ru");
        CHECK(ok("USE shop") && ok("INSERT INTO ordine VALUES (9, 1, 1)"), "privilege through two roles: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("RENAME USER lettore TO lettura") && has_row("SHOW GRANTS FOR ru", "GRANT `lettura` TO ru"), "rename a role: %s", g_err);
        db_shutdown();
        CHECK(db_init("sv_auth_test") && has_row("SHOW GRANTS FOR ru", "GRANT `lettura` TO ru") && auth_is_role("lettura") &&
              !db_login("lettura", "-"), "roles survive a restart: %s", g_err);
        CHECK(ok("REVOKE lettura FROM ru") && ok("REVOKE lettura FROM ru"), "revoke role: %s", g_err);
        db_set_user("ru");
        CHECK(denied("USE shop") && denied("SELECT * FROM shop.prodotto"), "revoked role: %s", g_err);
        db_set_user(NULL);
        CHECK(ok("GRANT r4 TO ru") && ok("DROP ROLE r4, r5") && !has_row("SHOW GRANTS FOR ru", "r4") &&
              !has_row("SHOW GRANTS FOR r3", "r4"), "DROP ROLE removes it from its holders: %s", g_err);
        CHECK(ok("DROP ROLE lettura, scrittore, r3") && ok("DROP USER ru"), "roles cleanup: %s", g_err);
    }

    // Solo ruoli e nessun utente: resta la modalità aperta
    db_shutdown();
    if (system("rm -rf sv_auth_test && mkdir -p sv_auth_test") != 0) return 1;
    CHECK(db_init("sv_auth_test") && ok("CREATE ROLE solo") && !db_has_users(), "roles alone keep open mode: %s", g_err);

    db_shutdown();
    if (system("rm -rf sv_auth_test")) {}
    if (g_fail) { printf("auth tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d auth checks passed\n", g_tests, g_tests);
    return 0;
}
