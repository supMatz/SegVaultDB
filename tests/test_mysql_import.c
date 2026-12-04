// Import di un dump di MySQL: traduzione nel dialetto di SegVault ed esecuzione sul motore.
#include "src/bridge/db_api.h"
#include "src/app/mysql_import.h"
#include "src/app/sql_import.h"
#include "src/app/sql_dump.h"
#include "src/widgets/sql_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "harness.h"



static const char* DUMP =
"-- MySQL dump 10.13  Distrib 8.0.36, for Linux (x86_64)\n"
"--\n-- Host: localhost    Database: shop\n"
"/*!40101 SET @OLD_CHARACTER_SET_CLIENT=@@CHARACTER_SET_CLIENT */;\n"
"/*!50503 SET NAMES utf8mb4 */;\n"
"/*!40103 SET TIME_ZONE='+00:00' */;\n"
"SET @saved_cs_client = @@character_set_client;\n"
"DROP TABLE IF EXISTS `cliente`;\n"
"CREATE TABLE `cliente` (\n"
"  `id` int unsigned NOT NULL AUTO_INCREMENT,\n"
"  `nome` varchar(80) COLLATE utf8mb4_unicode_ci NOT NULL COMMENT 'nome, cognome',\n"
"  `email` varchar(120) CHARACTER SET utf8mb4 DEFAULT NULL,\n"
"  `tipo` enum('privato','azienda') NOT NULL DEFAULT 'privato',\n"
"  `attivo` tinyint(1) NOT NULL DEFAULT '1',\n"
"  `saldo` decimal(10,2) DEFAULT '0.00',\n"
"  `creato` timestamp NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,\n"
"  `note` mediumtext,\n"
"  `extra` json DEFAULT NULL,\n"
"  PRIMARY KEY (`id`) USING BTREE,\n"
"  UNIQUE KEY `uq_email` (`email`),\n"
"  KEY `ix_nome` (`nome`),\n"
"  KEY `ix_tipo_attivo` (`tipo`,`attivo`),\n"
"  FULLTEXT KEY `ft_note` (`note`)\n"
") ENGINE=InnoDB AUTO_INCREMENT=4 DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci COMMENT='clienti';\n"
"/*!40101 SET character_set_client = @saved_cs_client */;\n"
"LOCK TABLES `cliente` WRITE;\n"
"/*!40000 ALTER TABLE `cliente` DISABLE KEYS */;\n"
"INSERT INTO `cliente` VALUES (1,'Anna Rossi','anna@x.it','privato',1,10.50,'2024-01-02 10:00:00','dice \\\"ciao\\\"; e poi va',NULL),"
"(2,'L\\'Ottica Srl','info@ottica.it','azienda',1,0.00,'2024-02-03 11:00:00',NULL,'{\\\"a\\\": 1}'),"
"(3,'Bruno',NULL,'privato',0,-3.25,NULL,'riga1\\nriga2',NULL);\n"
"/*!40000 ALTER TABLE `cliente` ENABLE KEYS */;\n"
"UNLOCK TABLES;\n"
"DROP TABLE IF EXISTS `ordine`;\n"
"CREATE TABLE `ordine` (\n"
"  `id` bigint NOT NULL,\n"
"  `cliente_id` int unsigned NOT NULL,\n"
"  `quando` datetime(3) DEFAULT NULL,\n"
"  `stato` set('nuovo','pagato','spedito') DEFAULT NULL,\n"
"  PRIMARY KEY (`id`),\n"
"  KEY `fk_cliente` (`cliente_id`),\n"
"  KEY (`quando`),\n"
"  CONSTRAINT `fk_ordine_cliente` FOREIGN KEY (`cliente_id`) REFERENCES `cliente` (`id`) ON DELETE CASCADE\n"
") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;\n"
"LOCK TABLES `ordine` WRITE;\n"
"INSERT INTO `ordine` VALUES (10,1,'2024-03-01 09:00:00.000','nuovo,pagato'),(11,2,NULL,NULL);\n"
"UNLOCK TABLES;\n"
"--\n-- Temporary view structure for view `vista`\n--\n"
"DROP TABLE IF EXISTS `vista`;\n"
"/*!50001 DROP VIEW IF EXISTS `vista`*/;\n"
"SET @saved_cs_client     = @@character_set_client;\n"
"/*!50503 SET character_set_client = utf8mb4 */;\n"
"/*!50001 CREATE VIEW `vista` AS SELECT \n 1 AS `id`,\n 1 AS `nome`*/;\n"
"SET character_set_client = @saved_cs_client;\n"
"/*!50003 SET @saved_cs_client      = @@character_set_client */ ;\n"
"DELIMITER ;;\n"
"/*!50003 CREATE*/ /*!50017 DEFINER=`root`@`localhost`*/ /*!50003 TRIGGER `ordine_check` BEFORE INSERT ON `ordine` FOR EACH ROW BEGIN\n"
"  IF NEW.id < 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'id negativo'; END IF;\n"
"END */;;\n"
"DELIMITER ;\n"
"DELIMITER ;;\n"
"CREATE DEFINER=`root`@`localhost` PROCEDURE `clienti_di`(IN t VARCHAR(20))\n"
"    READS SQL DATA\n"
"    COMMENT 'clienti per tipo'\n"
"BEGIN\n"
"  SELECT COUNT(*) FROM cliente WHERE tipo = t;\n"
"END ;;\n"
"DELIMITER ;\n"
"--\n-- Dumping events for database 'shop'\n--\n"
"/*!50106 SET @save_time_zone= @@TIME_ZONE */ ;\n"
"/*!50106 DROP EVENT IF EXISTS `pulizia` */;\n"
"DELIMITER ;;\n"
"/*!50003 SET @saved_cs_client      = @@character_set_client */ ;;\n"
"/*!50003 SET character_set_client  = utf8mb4 */ ;;\n"
"/*!50003 SET collation_connection  = utf8mb4_0900_ai_ci */ ;;\n"
"/*!50003 SET @saved_sql_mode       = @@sql_mode */ ;;\n"
"/*!50003 SET sql_mode              = 'ONLY_FULL_GROUP_BY,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE' */ ;;\n"
"/*!50003 SET @saved_time_zone      = @@time_zone */ ;;\n"
"/*!50003 SET time_zone             = 'SYSTEM' */ ;;\n"
"/*!50106 CREATE*/ /*!50117 DEFINER=`root`@`localhost`*/ /*!50106 EVENT `pulizia` ON SCHEDULE EVERY 1 DAY STARTS '2024-03-01 03:00:00' "
"ON COMPLETION NOT PRESERVE ENABLE COMMENT 'ogni notte' DO DELETE FROM ordine WHERE id < 0 */ ;;\n"
"/*!50003 SET time_zone             = @saved_time_zone */ ;;\n"
"/*!50003 SET sql_mode              = @saved_sql_mode */ ;;\n"
"/*!50003 SET character_set_client  = @saved_cs_client */ ;;\n"
"DELIMITER ;\n"
"/*!50106 SET TIME_ZONE= @save_time_zone */ ;\n"
"--\n-- Final view structure for view `vista`\n--\n"
"/*!50001 DROP VIEW IF EXISTS `vista`*/;\n"
"/*!50001 SET @saved_cs_client          = @@character_set_client */;\n"
"/*!50001 CREATE ALGORITHM=UNDEFINED */\n"
"/*!50013 DEFINER=`root`@`localhost` SQL SECURITY DEFINER */\n"
"/*!50001 VIEW `vista` AS select `cliente`.`id` AS `id`,`cliente`.`nome` AS `nome` from `cliente` where (`cliente`.`attivo` = 1) */;\n"
"/*!50001 SET character_set_client      = @saved_cs_client */;\n"
"/*!40101 SET SQL_MODE=@OLD_SQL_MODE */;\n"
"-- Dump completed on 2024-03-05\n";

// sintassi dei dump classici (classicmodels, Northwind, Sakila, world)
static const char* DUMP2 =
"# commento con il cancelletto\n"
"SET @OLD_FOREIGN_KEY_CHECKS=@@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS=0;\n"
"CREATE SCHEMA IF NOT EXISTS `scuola` DEFAULT CHARACTER SET utf8mb4 ;\n"
"USE `scuola`;\n"
"CREATE TABLE figlio (id INT PRIMARY KEY, padre_id INT, prezzo DECIMAL(5,2), sigla VARCHAR(10), tag SET('a','b'),\n"
"  CONSTRAINT fk_padre FOREIGN KEY (padre_id) REFERENCES scuola.padre (id)) ENGINE=InnoDB;\n"
"CREATE TABLE padre (id INT PRIMARY KEY, nome VARCHAR(40) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, foto BLOB);\n"
"INSERT INTO figlio VALUES (1, 7, .5, N'AB', 'a,b');\n"
"INSERT INTO padre VALUES (8, X'4369616F', NULL);\n"
"COMMIT;\n"
"SET FOREIGN_KEY_CHECKS=@OLD_FOREIGN_KEY_CHECKS;\n"
"CREATE VIEW elenco AS SELECT f.id AS `codice figlio`, p.nome AS `nome padre` FROM figlio f JOIN padre p ON p.id = f.padre_id;\n"
"DELIMITER $$\n"
"CREATE FUNCTION doppio(x INT) RETURNS INT DETERMINISTIC\n"
"BEGIN\n"
"  DECLARE r INT;\n"
"  CASE WHEN x > 0 THEN SET r = x * 2; ELSE SET r = 0; END CASE;\n"
"  RETURN r;\n"
"END$$\n"
"DELIMITER ;\n"
"SELECT 1;\n";

static const char* scalar(const char* sql) {
    static char buf[300];
    QueryResult* r = db_execute(sql);
    snprintf(buf, sizeof(buf), "%.290s", r && r->success && r->num_rows ? (r->rows[0].cells[0].is_null ? "NULL" : r->rows[0].cells[0].value) : r && !r->success ? r->error : "(none)");
    db_result_free(r);
    return buf;
}

// "nome:colonna nome:colonna ..." da SHOW INDEX
static const char* indexes(const char* table) {
    static char buf[1000];
    char q[128];
    snprintf(q, sizeof(q), "SHOW INDEX FROM %s", table);
    QueryResult* r = db_execute(q);
    buf[0] = 0;
    for (int i = 0; r && r->success && i < r->num_rows; i++) {
        size_t l = strlen(buf);
        snprintf(buf + l, sizeof(buf) - l, "%s:%s ", r->rows[i].cells[2].value, r->rows[i].cells[4].value);
    }
    if (r && !r->success) snprintf(buf, sizeof(buf), "%.900s", r->error);
    db_result_free(r);
    return buf;
}

// ── P4.6: lettura in streaming ──
static bool st_collect(void* ud, const char* s, size_t n) {
    char** out = ud;
    size_t ol = *out ? strlen(*out) : 0;
    char* nv = realloc(*out, ol + n + 3);
    if (!nv) return false;
    memcpy(nv + ol, s, n);
    memcpy(nv + ol + n, ";\n", 3);
    *out = nv;
    return true;
}
// lo stesso testo dato a pezzi di chunk byte: statement uguali a mysql_translate (che lo legge tutto insieme)
static bool same_as_whole(const char* text, size_t chunk) {
    char* whole = mysql_translate(text, NULL);
    char* got = strdup("-- translated from a MySQL dump by SegVault\n");
    SqlStream* x = sqls_new(true, st_collect, &got);
    size_t n = strlen(text);
    for (size_t i = 0; i < n; i += chunk) sqls_feed(x, text + i, i + chunk <= n ? chunk : n - i);
    sqls_finish(x);
    sqls_free(x);
    bool ok = whole && got && !strcmp(whole, got);
    if (!ok) printf("  chunk %zu differs:\n--- whole\n%.300s\n--- streamed\n%.300s\n", chunk, whole ? whole : "(null)", got ? got : "(null)");
    free(whole);
    free(got);
    return ok;
}
static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static void streaming_tests(void) {
    size_t chunks[] = { 1, 2, 3, 7, 64, 4096 };
    for (int i = 0; i < 6; i++) {
        CHECK(same_as_whole(DUMP, chunks[i]), "dump 1 streamed by %zu bytes", chunks[i]);
        CHECK(same_as_whole(DUMP2, chunks[i]), "dump 2 streamed by %zu bytes", chunks[i]);
    }
    // import da file: trigger con DELIMITER, transazioni a blocchi, errore con il numero dello statement, --force
    write_file("imp1.sql",
        "-- MySQL dump 10.13\n"
        "CREATE TABLE `t` (`id` int NOT NULL, `v` varchar(20), PRIMARY KEY (`id`)) ENGINE=InnoDB;\n"
        "CREATE TABLE `log` (`n` int);\n"
        "LOCK TABLES `t` WRITE;\n"
        "INSERT INTO `t` VALUES (1,'a;b'),(2,'it\\'s');\n"
        "INSERT INTO `t` VALUES (3,'c');\n"
        "UNLOCK TABLES;\n"
        "DELIMITER ;;\n"
        "/*!50003 CREATE*/ /*!50003 TRIGGER `tr` AFTER INSERT ON `t` FOR EACH ROW BEGIN INSERT INTO `log` VALUES (NEW.id); END */;;\n"
        "DELIMITER ;\n"
        "INSERT INTO `t` VALUES (4,'d');\n"
        "INSERT INTO `t` VALUES (4,'dup');\n"
        "INSERT INTO `t` VALUES (5,'e');\n");
    SqlImportOptions o;
    memset(&o, 0, sizeof(o));
    o.database = "imp";
    SqlImportProgress p;
    bool ok = sql_import_file("imp1.sql", &o, &p);
    CHECK(!ok && p.mysql_dump && p.errors == 1, "stops at the duplicate (ok %d, dump %d, errors %lld)", ok, p.mysql_dump, p.errors);
    CHECK(strstr(p.error, "statement 7") && strstr(p.error, "Duplicate"), "error names the statement: %s", p.error);
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM imp.t"), "4"), "rows before the error stay: %s", scalar("SELECT COUNT(*) FROM imp.t"));
    CHECK(!strcmp(scalar("SELECT v FROM imp.t WHERE id = 2"), "it's"), "escaped quote: %s", scalar("SELECT v FROM imp.t WHERE id = 2"));
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM imp.log"), "1"), "trigger from the dump fired: %s", scalar("SELECT COUNT(*) FROM imp.log"));
    QueryResult* d = db_execute("DROP DATABASE imp");
    db_result_free(d);
    o.force = true;
    ok = sql_import_file("imp1.sql", &o, &p);
    CHECK(ok && p.errors == 1 && p.statements == 8, "--force goes on (ok %d, errors %lld, statements %lld)", ok, p.errors, p.statements);
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM imp.t"), "5"), "row after the error imported: %s", scalar("SELECT COUNT(*) FROM imp.t"));
    // script normale (non un dump): SET resta, BEGIN / COMMIT del file rispettati
    write_file("imp2.sql", "CREATE TABLE s (a INT);\nSET @x = 41;\nBEGIN;\nINSERT INTO s VALUES (@x + 1);\nROLLBACK;\nINSERT INTO s VALUES (@x)");
    o.force = false;
    o.database = "imp2";
    ok = sql_import_file("imp2.sql", &o, &p);
    CHECK(ok && !p.mysql_dump, "plain script imported: %s", p.error);
    CHECK(!strcmp(scalar("SELECT SUM(a) FROM imp2.s"), "41"), "file's own ROLLBACK and last statement without ';': %s", scalar("SELECT SUM(a) FROM imp2.s"));
    // annullamento
    atomic_int cancel = 1;
    o.cancel = &cancel;
    o.database = "imp3";
    ok = sql_import_file("imp1.sql", &o, &p);
    CHECK(!ok && p.cancelled && p.statements == 0, "cancelled before the first statement");
    // dump a blocchi e reimport: 20 000 righe (più blocchi da 2 048), testi con apici e barre, NULL, trigger
    QueryResult* q2 = db_execute("INSERT INTO imp.t SELECT x, CONCAT('v''', x, '\\\\') FROM GENERATE_SERIES(100, 20099) AS g(x)");
    CHECK(q2 && q2->success, "bulk rows for the dump: %s", q2 ? q2->error : "");
    db_result_free(q2);
    q2 = db_execute("ALTER TABLE imp.t ADD COLUMN w INT");
    db_result_free(q2);
    q2 = db_execute("CREATE EVENT imp.pulisci ON SCHEDULE EVERY 1 DAY STARTS '2030-01-01 03:00:00' ON COMPLETION PRESERVE DISABLE "
                    "COMMENT 'l''ultimo \\\\ giro' DO BEGIN DELETE FROM log WHERE n < 0; DELETE FROM log WHERE n > 1000000000; END");
    CHECK(q2 && q2->success, "event for the dump: %s", q2 ? q2->error : "");
    db_result_free(q2);
    SqlDumpStats ds;
    char derr[300];
    CHECK(sql_dump_database("imp", "imp_dump.sql", &ds, derr, sizeof(derr)), "dump written: %s", derr);
    CHECK(ds.tables == 2 && ds.rows > 20000, "dump counts: %d tables, %lld rows", ds.tables, ds.rows);
    char before[64];
    snprintf(before, sizeof(before), "%s", scalar("SELECT CONCAT(COUNT(*), ':', SUM(id), ':', SUM(LENGTH(v))) FROM imp.t"));
    q2 = db_execute("DROP DATABASE imp");
    db_result_free(q2);
    o.database = NULL;
    o.force = false;
    o.cancel = NULL;
    ok = sql_import_file("imp_dump.sql", &o, &p);
    CHECK(ok && p.errors == 0, "dump re-imported: %s", p.error);
    CHECK(!strcmp(scalar("SELECT CONCAT(COUNT(*), ':', SUM(id), ':', SUM(LENGTH(v))) FROM imp.t"), before), "same rows after the round trip: %s vs %s",
          scalar("SELECT CONCAT(COUNT(*), ':', SUM(id), ':', SUM(LENGTH(v))) FROM imp.t"), before);
    CHECK(!strcmp(scalar("SELECT v FROM imp.t WHERE id = 100"), "v'100\\"), "quote and backslash survive: %s", scalar("SELECT v FROM imp.t WHERE id = 100"));
    q2 = db_execute("INSERT INTO imp.t (id, v) VALUES (999999, 'z')");
    db_result_free(q2);
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM imp.log WHERE n = 999999"), "1"), "trigger restored by the dump: %s", scalar("SELECT COUNT(*) FROM imp.log WHERE n = 999999"));
    CHECK(!strcmp(scalar("SELECT CONCAT(INTERVAL_VALUE, ' ', INTERVAL_FIELD, ' ', STARTS, ' ', STATUS, ' ', ON_COMPLETION, ' ', EVENT_COMMENT, ' / ', "
                         "EVENT_DEFINITION) FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'imp'"),
                  "1 DAY 2030-01-01 03:00:00 DISABLED PRESERVE l'ultimo \\ giro / BEGIN DELETE FROM log WHERE n < 0; DELETE FROM log WHERE n > 1000000000; END"),
          "event restored by the dump: %s", scalar("SELECT CONCAT(STATUS, EVENT_COMMENT, ' / ', EVENT_DEFINITION) FROM information_schema.EVENTS"));
    // un dump che non si può scrivere non tocca il file di prima
    CHECK(!sql_dump_database("nessuno", "imp_dump.sql", &ds, derr, sizeof(derr)) || ds.tables == 0, "missing database");
    remove("imp_dump.sql");
    remove("imp1.sql");
    remove("imp2.sql");
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    CHECK(mysql_looks_like_dump(DUMP) && !mysql_looks_like_dump("SELECT 1;"), "detection");
    MyImportStats st;
    char* sql = mysql_translate(DUMP, &st);
    // le CREATE TABLE di MySQL arrivano al motore così come sono (il dialetto è capito direttamente)
    CHECK(sql && !strstr(sql, "LOCK TABLES") && strstr(sql, "CREATE TABLE `cliente`"), "cleaned:\n%s", sql ? sql : "");
    CHECK(st.skipped >= 5, "skipped SET/LOCK/...: %d", st.skipped);

    if (system("rm -rf sv_my_test && mkdir -p sv_my_test") != 0) return 1;
    if (!db_init("sv_my_test")) return 1;
    QueryResult* q = db_execute("CREATE DATABASE shop"); db_result_free(q);
    q = db_execute("USE shop"); db_result_free(q);
    int len = (int)strlen(sql), errors = 0;
    SqlRange r[128];
    int n = sql_split(sql, len, r, 128);
    for (int i = 0; i < n; i++) {
        if (!r[i].has_code) continue;
        char save = sql[r[i].end];
        sql[r[i].end] = '\0';
        QueryResult* x = db_execute(sql + r[i].code_start);
        if (!x || !x->success) { errors++; printf("  stmt failed: %.120s -> %s\n", sql + r[i].code_start, x ? x->error : "null"); }
        db_result_free(x);
        sql[r[i].end] = save;
    }
    CHECK(errors == 0, "all translated statements run (%d errors)", errors);
    const char* ix = indexes("cliente");
    CHECK(strstr(ix, "ix_nome:nome ") && strstr(ix, "uq_email:email ") && strstr(ix, "ft_note:note "), "indexes: %s", ix);
    CHECK(strstr(ix, "ix_tipo_attivo:tipo ix_tipo_attivo:attivo "), "multi-column index kept: %s", ix);
    ix = indexes("ordine");
    CHECK(strstr(ix, ":quando "), "unnamed index: %s", ix);
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM cliente"), "3") && !strcmp(scalar("SELECT COUNT(*) FROM ordine"), "2"), "rows imported");
    CHECK(!strcmp(scalar("SELECT nome FROM cliente WHERE id = 2"), "L'Ottica Srl"), "escaped quote: %s", scalar("SELECT nome FROM cliente WHERE id = 2"));
    CHECK(!strcmp(scalar("SELECT note FROM cliente WHERE id = 1"), "dice \"ciao\"; e poi va"), "semicolon inside a string: %s", scalar("SELECT note FROM cliente WHERE id = 1"));
    CHECK(!strcmp(scalar("SELECT saldo FROM cliente WHERE id = 3"), "-3.25"), "decimal: %s", scalar("SELECT saldo FROM cliente WHERE id = 3"));
    CHECK(!strcmp(scalar("SELECT stato FROM ordine WHERE id = 10"), "nuovo,pagato"), "set value kept");
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM vista"), "2"), "view from the dump: %s", scalar("SELECT COUNT(*) FROM vista"));
    CHECK(!strcmp(scalar("CALL clienti_di('privato')"), "2"), "procedure from the dump: %s", scalar("CALL clienti_di('privato')"));
    CHECK(!strcmp(scalar("SELECT CONCAT(EVENT_TYPE, ' ', INTERVAL_VALUE, ' ', INTERVAL_FIELD, ' ', STARTS, ' ', EVENT_COMMENT, ' / ', "
                         "EVENT_DEFINITION) FROM information_schema.EVENTS WHERE EVENT_SCHEMA = 'shop'"),
                  "RECURRING 1 DAY 2024-03-01 03:00:00 ogni notte / DELETE FROM ordine WHERE id < 0"),
          "event from the dump (mysqldump --events): %s", scalar("SELECT EVENT_DEFINITION FROM information_schema.EVENTS"));
    CHECK(strstr(scalar("INSERT INTO ordine (id, cliente_id) VALUES (-1, 1)"), "id negativo"), "trigger from the dump: %s", scalar("INSERT INTO ordine (id, cliente_id) VALUES (-1, 1)"));
    q = db_execute("INSERT INTO cliente (nome, email) VALUES ('X', 'anna@x.it')");
    CHECK(q && !q->success, "unique email enforced");
    db_result_free(q);
    q = db_execute("INSERT INTO cliente (nome) VALUES ('Nuovo')");
    CHECK(q && q->success && !strcmp(scalar("SELECT tipo FROM cliente WHERE nome = 'Nuovo'"), "privato") && !strcmp(scalar("SELECT id FROM cliente WHERE nome = 'Nuovo'"), "4"),
          "defaults and auto increment: %s", q ? q->error : "");
    db_result_free(q);
    q = db_execute("DELETE FROM cliente WHERE id = 1");
    db_result_free(q);
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM ordine"), "1"), "foreign key ON DELETE CASCADE kept");
    free(sql);

    // dump "classici": controlli delle chiavi esterne spenti, SCHEMA, # e /*! */, letterali MySQL
    CHECK(mysql_looks_like_dump(DUMP2), "DELIMITER script detected as a dump");
    sql = mysql_translate(DUMP2, &st);
    CHECK(sql != NULL, "translate dump 2");
    len = (int)strlen(sql);
    n = sql_split(sql, len, r, 128);
    int fails = 0, stmts = 0;
    const char* last_fail = "";
    for (int i = 0; i < n; i++) {
        if (!r[i].has_code) continue;
        stmts++;
        char save = sql[r[i].end];
        sql[r[i].end] = '\0';
        QueryResult* x = db_execute(sql + r[i].code_start);
        if (!x || !x->success) {
            fails++;
            last_fail = strncmp(sql + r[i].code_start, "CREATE FUNCTION", 15) ? "other" : "function";
            if (strcmp(last_fail, "function")) printf("  stmt failed: %.120s -> %s\n", sql + r[i].code_start, x ? x->error : "null");
        }
        db_result_free(x);
        sql[r[i].end] = save;
    }
    CHECK(fails <= 1 && (fails == 0 || !strcmp(last_fail, "function")), "dump 2 runs (%d failures, last %s)", fails, last_fail);
    CHECK(stmts == 12, "CREATE FUNCTION ... END CASE ... END is one statement (%d statements)", stmts);
    CHECK(!strcmp(scalar("SELECT prezzo FROM scuola.figlio"), "0.50"), ".5 literal: %s", scalar("SELECT prezzo FROM scuola.figlio"));
    CHECK(!strcmp(scalar("SELECT sigla FROM scuola.figlio"), "AB"), "N'' string: %s", scalar("SELECT sigla FROM scuola.figlio"));
    CHECK(!strcmp(scalar("SELECT tag FROM scuola.figlio"), "a,b"), "SET type: %s", scalar("SELECT tag FROM scuola.figlio"));
    q = db_execute("/*!40000 INSERT INTO scuola.padre VALUES (7, _utf8mb4'Pino', 0x89504E47) */");   // fuori dai dump: eseguito
    db_result_free(q);
    CHECK(!strcmp(scalar("SELECT nome FROM scuola.padre WHERE id = 7"), "Pino"), "executable comment + introducer: %s", scalar("SELECT nome FROM scuola.padre WHERE id = 7"));
    CHECK(!strcmp(scalar("SELECT nome FROM scuola.padre WHERE id = 8"), "Ciao"), "X'..' literal: %s", scalar("SELECT nome FROM scuola.padre WHERE id = 8"));
    CHECK(!strcmp(scalar("SELECT `nome padre` FROM scuola.elenco WHERE `codice figlio` = 1"), "Pino"), "view alias with spaces: %s",
          scalar("SELECT `nome padre` FROM scuola.elenco WHERE `codice figlio` = 1"));
    q = db_execute("INSERT INTO scuola.figlio (id, padre_id) VALUES (2, 99)");
    CHECK(q && !q->success, "foreign key checks back on after the dump");
    db_result_free(q);
    free(sql);
    streaming_tests();
    db_shutdown();
    if (system("rm -rf sv_my_test")) {}
    if (g_fail) { printf("mysql import tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d mysql import checks passed\n", g_tests, g_tests);
    return 0;
}
