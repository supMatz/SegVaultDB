// Compatibilità con MySQL: il dialetto che usano le applicazioni PHP (WordPress, Laravel, ...).
//   make test_mysql && ./test_mysql
#include "src/bridge/db_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int tests = 0, failed = 0;

static void render(const QueryResult* r, char* out, size_t n) {
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; i < r->num_rows; i++)
        for (int c = 0; c < r->num_cols; c++) {
            const Cell* cell = &r->rows[i].cells[c];
            len += (size_t)snprintf(out + len, n - len, "%s%s", c ? "|" : (i ? ";" : ""), cell->is_null ? "NULL" : cell->value);
            if (len >= n) return;
        }
}

// expect: righe "a|b;c|d", "OK:n" (righe modificate), "#n" (numero di righe), "ERR:testo"
static void t(const char* sql, const char* expect) {
    tests++;
    QueryResult* r = db_execute(sql);
    char got[8192];
    if (!r) snprintf(got, sizeof(got), "ERR:(null result)");
    else if (!r->success) snprintf(got, sizeof(got), "ERR:%s", r->error);
    else if (r->num_cols == 0) snprintf(got, sizeof(got), "OK:%lld", r->rows_affected);
    else if (expect[0] == '#') snprintf(got, sizeof(got), "#%d", r->num_rows);
    else render(r, got, sizeof(got));
    bool ok = !strncmp(expect, "ERR:", 4) ? (!strncmp(got, "ERR:", 4) && strstr(got + 4, expect + 4)) : !strcmp(got, expect);
    if (!ok) { failed++; printf("FAIL %d: %s\n   expected: %s\n   got:      %s\n", tests, sql, expect, got); }
    db_result_free(r);
}

static void names(const char* sql, const char* expect) {
    tests++;
    QueryResult* r = db_execute(sql);
    char got[2048] = "";
    for (int c = 0; r && r->success && c < r->num_cols; c++)
        snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%s", c ? "|" : "", r->col_names[c]);
    if (!r || !r->success) snprintf(got, sizeof(got), "ERR:%s", r ? r->error : "null");
    if (strcmp(got, expect)) { failed++; printf("FAIL %d: %s\n   expected columns: %s\n   got:              %s\n", tests, sql, expect, got); }
    db_result_free(r);
}

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) { printf("cannot write %s\n", path); return; }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

int main(void) {
    char dir[] = "/tmp/svmysqlXXXXXX";
    if (!mkdtemp(dir) || !db_init(dir)) { printf("init failed\n"); return 1; }
    t("CREATE DATABASE wp", "OK:0");
    t("USE wp", "OK:0");

    // ── CREATE TABLE come lo scrive WordPress ──
    t("CREATE TABLE wp_posts (\n"
      " ID bigint(20) unsigned NOT NULL auto_increment,\n"
      " post_author bigint(20) unsigned NOT NULL default '0',\n"
      " post_date datetime NOT NULL default '0000-00-00 00:00:00',\n"
      " post_content longtext NOT NULL,\n"
      " post_title text NOT NULL,\n"
      " post_status varchar(20) NOT NULL default 'publish',\n"
      " post_password varchar(255) NOT NULL default '',\n"
      " post_name varchar(200) NOT NULL default '',\n"
      " menu_order int(11) NOT NULL default '0',\n"
      " price decimal(10,2) DEFAULT NULL COMMENT 'prezzo',\n"
      " kind enum('a','b','it''s') NOT NULL DEFAULT 'a',\n"
      " created timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,\n"
      " PRIMARY KEY  (ID),\n"
      " KEY post_name (post_name(191)),\n"
      " KEY type_status_date (post_status,post_date,ID),\n"
      " UNIQUE KEY uq_title (post_name, menu_order),\n"
      " FULLTEXT KEY ft (post_title, post_content)\n"
      ") ENGINE=InnoDB DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_520_ci AUTO_INCREMENT=100", "OK:0");
    t("CREATE TABLE IF NOT EXISTS `t2` (`id` INT NOT NULL, `v` TINYINT(1) DEFAULT 1, PRIMARY KEY (`id`)) ENGINE=MyISAM DEFAULT CHARSET=latin1", "OK:0");
    t("CREATE TABLE bad (id INT, PARTITION BY HASH(id))", "ERR:");
    // P4.25: i dump con tabelle partizionate si importano; le righe stanno in un solo heap, con un avviso
    t("CREATE TABLE pp (id INT PRIMARY KEY) /*!50100 PARTITION BY HASH (id) PARTITIONS 4 */", "OK:0");
    t("SHOW WARNINGS", "Warning|1478|Partitioning is ignored: table 'pp' is stored unpartitioned");
    t("CREATE TABLE pr (y INT) PARTITION BY RANGE (y) (PARTITION p0 VALUES LESS THAN (2025), PARTITION p1 VALUES LESS THAN MAXVALUE);", "OK:0");
    t("CREATE TABLE pl (c CHAR(2)) PARTITION BY LIST COLUMNS (c) SUBPARTITION BY KEY (c) (PARTITION a VALUES IN ('it', 'fr'))", "OK:0");
    t("INSERT INTO pr VALUES (2024), (2030)", "OK:2");
    t("SELECT COUNT(*) FROM pr", "2");
    t("CREATE TABLE pe (id INT) PARTITION HASH (id)", "ERR:Expected BY");
    t("CREATE TABLE pe (id INT) PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (1)", "ERR:Expected ')'");
    t("ALTER TABLE pr DROP PARTITION p0", "ERR:");
    t("DROP TABLE pp, pr, pl", "OK:0");
    t("INSERT INTO wp_posts (post_content, post_title, post_name) VALUES ('c', 't', 'n1')", "OK:1");
    t("SELECT ID, post_password, post_date, post_status, kind, menu_order FROM wp_posts", "100||0000-00-00 00:00:00|publish|a|0");
    t("SELECT created IS NOT NULL FROM wp_posts", "1");
    t("INSERT INTO wp_posts (post_content, post_title, post_name, kind) VALUES ('c', 't', 'n2', 'zz')", "ERR:");
    t("INSERT INTO wp_posts (post_content, post_title, post_name, kind) VALUES ('c', 't', 'n3', 'it''s')", "OK:1");
    t("INSERT INTO wp_posts (post_content, post_title, post_name, post_author) VALUES ('c', 't', 'n4', -1)", "ERR:out of range");
    t("INSERT INTO wp_posts (post_content, post_title, post_name, price) VALUES ('c', 't', 'n5', 1.255), ('c', 't', 'n6', '7'), ('c', 't', 'n7', -0.004)", "OK:3");
    t("SELECT price FROM wp_posts WHERE price IS NOT NULL ORDER BY ID", "1.26;7.00;0.00");

    // ── SHOW e information_schema ──
    names("SHOW FULL COLUMNS FROM wp_posts", "Field|Type|Collation|Null|Key|Default|Extra|Privileges|Comment");
    t("SELECT COLUMN_TYPE, IS_NULLABLE, COLUMN_KEY, EXTRA FROM (SELECT * FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = 'wp' AND TABLE_NAME = 'wp_posts' AND COLUMN_NAME = 'ID') AS x", "bigint(20) unsigned|NO|PRI|auto_increment");
    t("SHOW COLUMNS FROM wp_posts LIKE 'ID'", "ID|bigint(20) unsigned|NO|PRI|NULL|auto_increment");
    t("SHOW COLUMNS FROM wp_posts WHERE `Field` = 'price'", "price|decimal(10,2)|YES||NULL|");
    t("SHOW COLUMNS FROM wp_posts LIKE 'kind'", "kind|enum('a','b','it''s')|NO||a|");
    t("SHOW FIELDS FROM wp_posts FROM wp LIKE 'created'", "created|timestamp|NO||CURRENT_TIMESTAMP|DEFAULT_GENERATED on update CURRENT_TIMESTAMP");
    t("SELECT Key_name, Seq_in_index, Column_name, Non_unique FROM (SHOW INDEX FROM wp_posts) AS i", "ERR:");
    names("SHOW INDEX FROM wp_posts", "Table|Non_unique|Key_name|Seq_in_index|Column_name|Collation|Cardinality|Sub_part|Packed|Null|Index_type|Comment|Index_comment|Visible|Expression");
    t("SHOW KEYS FROM wp_posts WHERE Key_name = 'type_status_date'", "#3");
    t("SELECT INDEX_NAME, SEQ_IN_INDEX, COLUMN_NAME FROM information_schema.STATISTICS WHERE TABLE_SCHEMA = 'wp' AND TABLE_NAME = 'wp_posts' AND INDEX_NAME = 'uq_title' ORDER BY SEQ_IN_INDEX", "uq_title|1|post_name;uq_title|2|menu_order");
    t("SELECT INDEX_TYPE FROM information_schema.STATISTICS WHERE INDEX_NAME = 'ft' AND SEQ_IN_INDEX = 1", "FULLTEXT");
    t("SHOW TABLES LIKE 'wp\\_%'", "wp_posts");
    names("SHOW TABLES", "Tables_in_wp");
    t("SHOW TABLES FROM wp LIKE 't%'", "t2");
    t("SELECT `Name`, `Engine`, `Rows`, `Auto_increment`, `Collation`, `Comment` FROM (SELECT * FROM information_schema.TABLES) AS x", "ERR:");
    t("SHOW TABLE STATUS LIKE 'wp_posts'", "#1");
    t("SELECT TABLE_NAME, TABLE_TYPE, ENGINE, AUTO_INCREMENT, TABLE_COLLATION FROM information_schema.TABLES WHERE TABLE_SCHEMA = 'wp' ORDER BY TABLE_NAME",
      "t2|BASE TABLE|InnoDB|NULL|latin1_swedish_ci;wp_posts|BASE TABLE|InnoDB|105|utf8mb4_unicode_520_ci");
    t("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = 'wp'", "1");
    t("SELECT DATA_TYPE, CHARACTER_MAXIMUM_LENGTH, NUMERIC_PRECISION, NUMERIC_SCALE FROM information_schema.COLUMNS WHERE TABLE_NAME = 'wp_posts' AND COLUMN_NAME = 'price'", "decimal|NULL|10|2");
    t("SELECT CONSTRAINT_TYPE FROM information_schema.TABLE_CONSTRAINTS WHERE TABLE_NAME = 'wp_posts' ORDER BY CONSTRAINT_TYPE", "CHECK;PRIMARY KEY;UNIQUE");
    t("DELETE FROM information_schema.TABLES", "ERR:read-only");
    // T2: vincoli e viste in information_schema (tools/coverage.py --missed src/query/infoschema.c)
    t("CREATE TABLE isp (id INT PRIMARY KEY, c CHAR(3), b BOOL, d DECIMAL)", "OK:0");
    t("CREATE TABLE isc (k INT PRIMARY KEY, p INT, q INT, r INT, s INT, CHECK (k > 0), FOREIGN KEY (p) REFERENCES isp(id) ON DELETE CASCADE ON UPDATE RESTRICT, FOREIGN KEY (q) REFERENCES isp ON DELETE SET NULL, FOREIGN KEY (r) REFERENCES isp(id) ON DELETE SET DEFAULT ON UPDATE CASCADE)", "OK:0");
    t("SELECT COLUMN_NAME, COLUMN_TYPE FROM information_schema.COLUMNS WHERE TABLE_NAME = 'isp' ORDER BY ORDINAL_POSITION", "id|int;c|char(3);b|tinyint(1);d|decimal(65,30)");
    t("SELECT CONSTRAINT_NAME, COLUMN_NAME, ORDINAL_POSITION, REFERENCED_TABLE_NAME, REFERENCED_COLUMN_NAME FROM information_schema.KEY_COLUMN_USAGE WHERE TABLE_NAME = 'isc' ORDER BY COLUMN_NAME", "PRIMARY|k|1|NULL|NULL;fk_isc_1|p|1|isp|id;fk_isc_2|q|1|isp|id;fk_isc_3|r|1|isp|id");
    t("SELECT DELETE_RULE, UPDATE_RULE, REFERENCED_TABLE_NAME FROM information_schema.REFERENTIAL_CONSTRAINTS WHERE TABLE_NAME = 'isc' ORDER BY DELETE_RULE", "CASCADE|RESTRICT|isp;SET DEFAULT|CASCADE|isp;SET NULL|NO ACTION|isp");
    t("SELECT CHECK_CLAUSE FROM information_schema.CHECK_CONSTRAINTS WHERE CONSTRAINT_SCHEMA = 'wp'", "`kind` IN ('a','b','it''s');k > 0");
    t("CREATE VIEW isv AS SELECT id FROM isp", "OK:0");
    t("SELECT TABLE_NAME, VIEW_DEFINITION, IS_UPDATABLE FROM information_schema.VIEWS WHERE TABLE_SCHEMA = 'wp'", "isv|SELECT id FROM isp|NO");
    t("DROP VIEW isv", "OK:0");
    t("DROP TABLE isc", "OK:0");
    t("DROP TABLE isp", "OK:0");
    t("SELECT * FROM information_schema.NOPE", "ERR:Unknown table");
    // P4.5: information_schema si descrive da sé, le tabelle che gli strumenti cercano, SHOW STATUS LIKE, sql_mode
    t("SELECT TABLE_TYPE FROM information_schema.TABLES WHERE TABLE_SCHEMA = 'information_schema' AND TABLE_NAME = 'COLUMNS'", "SYSTEM VIEW");
    t("SELECT COUNT(*) > 30 FROM information_schema.TABLES WHERE TABLE_SCHEMA = 'information_schema'", "1");
    t("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = 'information_schema' AND TABLE_NAME = 'KEYWORDS' ORDER BY ORDINAL_POSITION", "WORD;RESERVED");
    t("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = 'information_schema'", "1");
    // B4: gli schemi virtuali compaiono in SHOW DATABASES e SCHEMATA, come in MySQL
    t("SHOW DATABASES LIKE '%schema'", "information_schema;performance_schema");
    t("SHOW DATABASES LIKE 'sys'", "sys");
    t("SHOW DATABASES LIKE 'mysql'", "mysql");
    t("SELECT COUNT(*) FROM information_schema.SCHEMATA WHERE SCHEMA_NAME IN ('mysql', 'performance_schema', 'sys')", "3");
    t("SELECT RESERVED FROM information_schema.KEYWORDS WHERE WORD = 'SELECT'", "1");
    t("SELECT CHARACTER_SET_NAME FROM information_schema.COLLATION_CHARACTER_SET_APPLICABILITY WHERE COLLATION_NAME = 'utf8mb4_bin'", "utf8mb4");
    t("SELECT COUNT(*) FROM information_schema.SCHEMA_PRIVILEGES", "0");
    t("SELECT COUNT(*) FROM information_schema.TABLE_PRIVILEGES", "0");
    t("SELECT COUNT(*) FROM information_schema.COLUMN_PRIVILEGES", "0");
    t("SELECT COUNT(*) FROM information_schema.FILES", "0");
    t("SELECT COUNT(*) FROM information_schema.INNODB_TRX", "0");
    t("SELECT PRIVILEGE_TYPE FROM information_schema.USER_PRIVILEGES WHERE PRIVILEGE_TYPE = 'ALTER'", "ALTER");
    t("CREATE TABLE geo (id INT, p POINT)", "OK:0");
    t("SELECT TABLE_NAME, COLUMN_NAME, GEOMETRY_TYPE_NAME FROM information_schema.ST_GEOMETRY_COLUMNS", "geo|p|point");
    t("DROP TABLE geo", "OK:0");
    t("SHOW STATUS LIKE 'Innodb_page_size'", "Innodb_page_size|4096");
    t("SHOW GLOBAL STATUS WHERE Variable_name = 'Innodb_deadlocks'", "Innodb_deadlocks|0");
    t("SELECT VARIABLE_VALUE > 0 FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME = 'Open_tables'", "1");
    t("SELECT @@sql_mode", "PIPES_AS_CONCAT,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE");
    // P4.5: SET sql_mode cambia i controlli della sessione. Senza STRICT_* (WordPress toglie le modalità strict) INSERT e
    // UPDATE correggono il valore come MySQL invece di fallire: testo troncato, numero portato entro i limiti, testo non
    // numerico a 0 (o il numero iniziale), data non valida a zero
    t("CREATE TABLE sm (id INT PRIMARY KEY, s VARCHAR(5), n TINYINT, d DATE, i INT, u INT UNSIGNED, x DECIMAL(4,1), dt DATETIME)", "OK:0");
    t("INSERT INTO sm (id, s) VALUES (1, 'abcdefgh')", "ERR:too long");
    t("SET SESSION sql_mode = 'no_engine_substitution, ,error_for_division_by_zero'", "OK:0");
    t("SELECT @@sql_mode", "NO_ENGINE_SUBSTITUTION,ERROR_FOR_DIVISION_BY_ZERO");
    t("INSERT INTO sm VALUES (1, 'abcdefgh', 300, '2024-13-45', '12abc', -5, 12345.6, 'yesterday')", "OK:1");
    t("SELECT * FROM sm", "1|abcde|127|0000-00-00|12|0|999.9|0000-00-00 00:00:00");
    t("UPDATE sm SET s = 'zzzzzzzz', n = -1000, i = 'x' WHERE id = 1", "OK:1");
    t("SELECT s, n, i FROM sm", "zzzzz|-128|0");
    // P4.5: ogni valore corretto produce un avviso, come MySQL (SHOW WARNINGS, @@warning_count, SHOW COUNT(*))
    t("INSERT INTO sm VALUES (3, 'abcdefgh', 300, '2024-13-45', '12abc', -5, 12345.6, 'yesterday')", "OK:1");
    t("SHOW WARNINGS", "#7");
    t("SHOW WARNINGS LIMIT 2", "#2");
    t("SHOW WARNINGS LIMIT 0, 1", "Warning|1264|Out of range value for column 'u' at row 1");
    t("SHOW COUNT(*) WARNINGS", "7");
    t("SELECT @@warning_count", "7");
    t("SHOW WARNINGS", "#0");                       // il SELECT precedente li ha azzerati
    t("DELETE FROM sm WHERE id = 3", "OK:1");
    t("SHOW WARNINGS", "#0");
    t("SELECT @@warning_count", "0");
    t("SET @@session.sql_mode = (SELECT CONCAT(@@sql_mode, ',STRICT_TRANS_TABLES'))", "OK:0");
    t("SELECT @@sql_mode", "NO_ENGINE_SUBSTITUTION,ERROR_FOR_DIVISION_BY_ZERO,STRICT_TRANS_TABLES");
    t("UPDATE sm SET s = 'zzzzzzzz'", "ERR:too long");
    t("SET sql_mode = ''", "OK:0");
    t("SELECT @@sql_mode", "");
    t("INSERT INTO sm (id, s) VALUES (2, 'αβγδεζη')", "OK:1");                  // troncato a 5 caratteri, non byte
    t("SELECT s FROM sm WHERE id = 2", "αβγδε");
    t("SET sql_mode = DEFAULT", "OK:0");
    t("SELECT @@sql_mode", "PIPES_AS_CONCAT,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE");
    t("DROP TABLE sm", "OK:0");
    // CR-B10: ADD COLUMN ... AFTER col / FIRST mettono la colonna in quel posto (prima andava sempre in fondo); i vincoli
    // sulle colonne spostate restano validi
    t("CREATE TABLE ac (id INT PRIMARY KEY, c INT UNIQUE)", "OK:0");
    t("INSERT INTO ac VALUES (1, 3)", "OK:1");
    t("ALTER TABLE ac ADD COLUMN b INT DEFAULT 2 AFTER id", "OK:0");
    t("SELECT * FROM ac", "1|2|3");
    t("ALTER TABLE ac ADD z VARCHAR(5) DEFAULT 'z' FIRST", "OK:0");
    t("SELECT * FROM ac", "z|1|2|3");
    t("SELECT GROUP_CONCAT(COLUMN_NAME ORDER BY ORDINAL_POSITION) FROM information_schema.COLUMNS WHERE TABLE_NAME = 'ac'", "z,id,b,c");
    t("INSERT INTO ac (id, c) VALUES (2, 3)", "ERR:");                       // UNIQUE su c ancora controllato
    t("INSERT INTO ac (id, c) VALUES (1, 4)", "ERR:");                       // e la chiave primaria su id
    t("INSERT INTO ac (id, c) VALUES (2, 4)", "OK:1");
    t("SELECT z, id, b, c FROM ac WHERE id = 2", "z|2|2|4");
    t("CREATE TABLE acc (k INT PRIMARY KEY, ac_id INT, FOREIGN KEY (ac_id) REFERENCES ac(id))", "OK:0");
    t("ALTER TABLE acc ADD note TEXT FIRST", "OK:0");
    t("INSERT INTO acc (k, ac_id) VALUES (1, 99)", "ERR:");                  // chiave esterna ancora controllata
    t("INSERT INTO acc (k, ac_id) VALUES (1, 2)", "OK:1");
    t("ALTER TABLE ac ADD w INT AFTER nope", "ERR:Unknown column 'nope'");
    t("DROP TABLE acc", "OK:0");
    t("DROP TABLE ac", "OK:0");
    // CR-B10: aritmetica UNSIGNED: con un intero UNSIGNED il risultato resta UNSIGNED e un valore negativo o oltre
    // 2^64-1 è l'errore 1690 di MySQL (prima CAST(2 AS UNSIGNED) - 3 dava -1); un DECIMAL o un testo restano con segno
    t("SELECT CAST(2 AS UNSIGNED) - 3", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(2 AS UNSIGNED) - 1", "1");
    t("SELECT 3 - CAST(2 AS UNSIGNED)", "1");
    t("SELECT CAST(2 AS UNSIGNED) + 3", "5");
    t("SELECT CAST(2 AS UNSIGNED) * 3", "6");
    t("SELECT CAST(0 AS UNSIGNED) - 1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(18446744073709551615 AS UNSIGNED) + 1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(18446744073709551615 AS UNSIGNED)", "18446744073709551615");
    t("SELECT CAST(-1 AS UNSIGNED)", "18446744073709551615");
    t("SELECT CAST(2 AS UNSIGNED) - -3", "5");
    t("SELECT CAST(5 AS UNSIGNED) + -3", "2");
    t("SELECT CAST(2 AS UNSIGNED) + -3", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(0 AS UNSIGNED) * -1", "0");
    t("SELECT CAST(2 AS UNSIGNED) * -1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(2 AS UNSIGNED) - 3.5", "-1.5");                            // un DECIMAL resta con segno
    t("SELECT CAST(2 AS UNSIGNED) - '3'", "-1");                              // come un testo
    t("SELECT (CAST(2 AS UNSIGNED) + 1) - 5", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT (SELECT CAST(2 AS UNSIGNED)) - 3", "ERR:BIGINT UNSIGNED value is out of range");   // anche da una subquery
    t("SELECT CAST(5 AS UNSIGNED) DIV 2", "2");
    t("SELECT CAST(5 AS UNSIGNED) DIV 2.5", "2");                             // DIV resta UNSIGNED anche con un DECIMAL
    t("SELECT (CAST(5 AS UNSIGNED) DIV 2.5) - 3", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(5 AS UNSIGNED) DIV '2'", "2");                             // e con un testo numerico
    t("SELECT CAST(5 AS UNSIGNED) DIV -1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT (CAST(5 AS UNSIGNED) DIV 2) - 3", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT CAST(5 AS UNSIGNED) MOD -2", "1");
    t("SELECT (CAST(5 AS UNSIGNED) MOD 2) - 3", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT (CAST(5 AS UNSIGNED) MOD 2.5) - 1", "-1.0");
    // le colonne UNSIGNED (anche oltre 2^63) si comportano allo stesso modo, anche dopo un riavvio (il tipo è nel catalogo)
    t("CREATE TABLE un (id INT PRIMARY KEY, u BIGINT UNSIGNED)", "OK:0");
    t("INSERT INTO un VALUES (1, 0), (2, 18446744073709551615)", "OK:2");
    t("SELECT u - 1 FROM un WHERE id = 1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT u + 1 FROM un WHERE id = 1", "1");
    t("SELECT u + 1 FROM un WHERE id = 2", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT u - 1 FROM un WHERE id = 2", "18446744073709551614");
    t("UPDATE un SET u = u + 1 WHERE id = 1", "OK:1");
    t("SELECT u FROM un WHERE id = 1", "1");
    t("UPDATE un SET u = u - 2 WHERE id = 1", "ERR:BIGINT UNSIGNED value is out of range");
    t("SELECT u FROM un WHERE id = 1", "1");
    // VALUES(u) in ON DUPLICATE KEY UPDATE restituisce il valore senza segno, non i bit negativi
    t("INSERT INTO un VALUES (1, 18446744073709551615) ON DUPLICATE KEY UPDATE u = VALUES(u)", "OK:2");
    t("SELECT u FROM un WHERE id = 1", "18446744073709551615");
    t("DROP TABLE un", "OK:0");
    // FULLTEXT
    t("CREATE TABLE ft (id INT PRIMARY KEY, t TEXT, FULLTEXT KEY (t))", "OK:0");
    t("INSERT INTO ft VALUES (1, 'hello world'), (2, 'hello database'), (3, 'world database')", "OK:3");
    t("SELECT id FROM ft WHERE MATCH(t) AGAINST('hello')", "1;2");
    t("DROP TABLE ft", "OK:0");
    // il motore predefinito è quello che SHOW ENGINES e SHOW CREATE TABLE mostrano (Adminer lo preseleziona)
    t("SELECT @@default_storage_engine, @@storage_engine", "InnoDB|InnoDB");
    // P3.13: le colonne delle viste in information_schema.COLUMNS e SHOW COLUMNS (Adminer non apriva una vista): quelle
    // che vengono da una colonna ne prendono la definizione, le calcolate il tipo del risultato; una vista guasta non
    // ha colonne ma non fa fallire la lettura
    t("CREATE TABLE vb (id INT PRIMARY KEY, name VARCHAR(20) NOT NULL, price DECIMAL(6,2))", "OK:0");
    t("CREATE VIEW vw AS SELECT id, name AS n, price * 2 AS p2 FROM vb", "OK:0");
    t("INSERT INTO vb VALUES (1, 'a', 1.50)", "OK:1");
    t("SELECT GROUP_CONCAT(CONCAT(COLUMN_NAME, ' ', COLUMN_TYPE, ' ', IS_NULLABLE) ORDER BY ORDINAL_POSITION SEPARATOR ', ') "
      "FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'vw'", "id int NO, n varchar(20) NO, p2 decimal(65,30) YES");
    t("SHOW COLUMNS FROM vw", "id|int|NO||NULL|;n|varchar(20)|NO||NULL|;p2|decimal(65,30)|YES||NULL|");
    t("CREATE TABLE vgone (a INT)", "OK:0");
    t("CREATE VIEW vbroken AS SELECT a FROM vgone", "OK:0");
    t("DROP TABLE vgone", "OK:0");
    t("SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME IN ('vw', 'vbroken')", "3");
    t("ALTER TABLE vb MODIFY name VARCHAR(30) NOT NULL", "OK:0");           // la cache segue lo schema
    t("SELECT COLUMN_TYPE FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'vw' AND COLUMN_NAME = 'n'", "varchar(30)");
    t("DROP VIEW vbroken", "OK:0");
    t("DROP VIEW vw", "OK:0");
    t("DROP TABLE vb", "OK:0");
    // nomi delle colonne del risultato come in MySQL: il testo scritto dell'espressione (maiuscole e spazi come sono),
    // il valore di un letterale stringa; gli alias automatici non cambiano come si risolvono ORDER BY / GROUP BY
    t("CREATE TABLE nm (a INT, b INT)", "OK:0");
    t("INSERT INTO nm VALUES (1, 2), (3, 4)", "OK:2");
    names("SELECT count(*), Upper('x'), a+b, a + b,  1+1 , 'abc', NULL, -1, 2.50, a, nm.b FROM nm", "count(*)|Upper('x')|a+b|a + b|1+1|abc|NULL|-1|2.50|a|b");
    names("SELECT COUNT(*) AS n, max(a) FROM nm", "n|max(a)");
    names("SELECT (SELECT max(b) FROM nm)", "(SELECT max(b) FROM nm)");
    t("SELECT a+b FROM nm ORDER BY a+b DESC", "7;3");
    t("SELECT a, count(*) FROM nm GROUP BY a ORDER BY a", "1|1;3|1");
    t("SELECT 'a' FROM nm ORDER BY a DESC LIMIT 1", "a");                 // ORDER BY a: la colonna, non il letterale
    t("CREATE TABLE nm2 AS SELECT a+b, upper('q') FROM nm", "OK:2");
    names("SELECT * FROM nm2", "a+b|upper('q')");
    t("DROP TABLE nm2", "OK:0");
    t("DROP TABLE nm", "OK:0");
    // P4.5: USE information_schema (phpMyAdmin, script): le tabelle virtuali senza prefisso, DATABASE(), SHOW TABLES;
    // niente scritture; USE di un altro database torna indietro
    t("USE information_schema", "OK:0");
    t("SELECT DATABASE()", "information_schema");
    t("SELECT COUNT(*) > 0 FROM COLUMNS WHERE TABLE_SCHEMA = 'wp'", "1");
    t("SELECT TABLE_NAME FROM TABLES WHERE TABLE_SCHEMA = 'information_schema' AND TABLE_NAME = 'ROUTINES'", "ROUTINES");
    t("SHOW TABLES LIKE 'PARAMETERS'", "PARAMETERS");
    t("CREATE TABLE nope (a INT)", "ERR:");
    t("INSERT INTO COLUMNS VALUES (1)", "ERR:");
    t("SELECT @@version_comment IS NOT NULL", "1");
    t("USE wp", "OK:0");
    t("SELECT DATABASE()", "wp");
    // P4.5: gli schemi mysql, performance_schema e sys virtuali, sola lettura, per gli strumenti che li interrogano
    t("SELECT User, Select_priv, Grant_priv FROM mysql.user", "root|Y|Y");
    t("SELECT COUNT(*) FROM mysql.db", "0");
    t("SELECT COUNT(*) FROM mysql.tables_priv", "0");
    t("SELECT VARIABLE_VALUE > 0 FROM performance_schema.global_status WHERE VARIABLE_NAME = 'Open_tables'", "1");
    t("SELECT COUNT(*) FROM sys.schema_unused_indexes", "0");
    t("SELECT * FROM mysql.nope", "ERR:doesn't exist");
    t("INSERT INTO mysql.user (User) VALUES ('x')", "ERR:read-only");
    t("SELECT @@gtid_executed", "");
    t("USE mysql", "OK:0");
    t("SELECT DATABASE()", "mysql");
    t("SELECT User FROM user", "root");
    t("SHOW TABLES LIKE 'tables_priv'", "tables_priv");
    t("CREATE TABLE nope (a INT)", "ERR:");
    t("USE sys", "OK:0");
    t("SELECT COUNT(*) FROM schema_unused_indexes", "0");
    t("CREATE DATABASE sys", "OK:0");                       // un database vero con quel nome vince
    t("USE sys", "OK:0");
    t("CREATE TABLE schema_unused_indexes (a INT)", "OK:0");
    t("INSERT INTO schema_unused_indexes VALUES (7)", "OK:1");
    t("SELECT a FROM sys.schema_unused_indexes", "7");
    t("DROP DATABASE sys", "OK:0");
    t("USE wp", "OK:0");
    // binlog mai acceso (P4.4): i SHOW degli strumenti danno insiemi vuoti con le colonne di MySQL
    names("SHOW BINLOG EVENTS", "Log_name|Pos|Event_type|Server_id|End_log_pos|Info");
    t("SHOW BINLOG EVENTS IN 'binlog.000001' FROM 4 LIMIT 0, 25", "");
    names("SHOW RELAYLOG EVENTS", "Log_name|Pos|Event_type|Server_id|End_log_pos|Info");
    // P4.31: SHOW OPEN TABLES, ENGINE INNODB STATUS, PROFILES
    names("SHOW OPEN TABLES", "Database|Table|In_use|Name_locked");
    t("SHOW OPEN TABLES FROM wp LIKE 'wp_posts'", "wp|wp_posts|0|0");
    t("SHOW OPEN TABLES IN wp WHERE `Table` = 'wp_posts'", "wp|wp_posts|0|0");
    t("SHOW OPEN TABLES FROM nessuno", "");
    names("SHOW ENGINE INNODB STATUS", "Type|Name|Status");
    t("SHOW ENGINE INNODB STATUS", "#1");
    t("SHOW ENGINE INNODB MUTEX", "");
    t("SHOW ENGINE INNODB FOO", "ERR:STATUS or MUTEX");
    names("SHOW PROFILES", "Query_ID|Duration|Query");
    t("SHOW PROFILES", "");
    // P4.31 gruppo 3: rifiutati con un messaggio che nomina la funzione
    t("HANDLER wp_posts OPEN", "ERR:HANDLER is not supported");
    t("XA START 'x'", "ERR:XA transactions are not supported");
    t("SELECT * FROM wp_posts TABLESAMPLE SYSTEM (10)", "ERR:TABLESAMPLE is not supported");
    t("SELECT * FROM wp_posts AS p TABLESAMPLE BERNOULLI (5)", "ERR:TABLESAMPLE is not supported");
    names("SHOW BINARY LOGS", "Log_name|File_size|Encrypted");
    names("SHOW MASTER LOGS", "Log_name|File_size|Encrypted");
    // P4.4 fase 1: le variabili del binlog rispondono come un MySQL con log_bin = OFF (anche sul protocollo)
    t("SELECT @@log_bin, @@server_id, @@binlog_format, @@log_bin_trust_function_creators", "0|1|ROW|0");
    t("SELECT @@max_binlog_size, @@sync_binlog, @@binlog_checksum", "1073741824|1|CRC32");
    names("SHOW VARIABLES LIKE 'server_id'", "Variable_name|Value");
    t("SHOW REPLICA STATUS", "");
    names("SHOW SLAVE STATUS", "Slave_IO_State|Master_Host|Master_User|Master_Port|Slave_IO_Running|Slave_SQL_Running|Seconds_Behind_Master");
    names("SHOW REPLICA STATUS FOR CHANNEL 'x'", "Replica_IO_State|Source_Host|Source_User|Source_Port|Replica_IO_Running|Replica_SQL_Running|Seconds_Behind_Source");
    names("SHOW REPLICAS", "Server_Id|Host|Port|Source_Id|Replica_UUID");
    names("SHOW SLAVE HOSTS", "Server_id|Host|Port|Master_id|Slave_UUID");
    // il dump di phpMyAdmin: tabella senza AUTO_INCREMENT, poi ADD PRIMARY KEY e MODIFY ... AUTO_INCREMENT, AUTO_INCREMENT=n
    // (prima AUTO_INCREMENT si perdeva e ALTER TABLE non accettava opzioni di tabella)
    t("CREATE TABLE pd (id INT NOT NULL, v VARCHAR(5))", "OK:0");
    t("INSERT INTO pd VALUES (1, 'a'), (2, 'b')", "OK:2");
    t("ALTER TABLE pd ADD PRIMARY KEY (id)", "OK:0");
    t("ALTER TABLE pd MODIFY id int NOT NULL AUTO_INCREMENT, AUTO_INCREMENT=10", "OK:0");
    t("INSERT INTO pd (v) VALUES ('c')", "OK:1");
    t("SELECT id FROM pd WHERE v = 'c'", "10");
    t("ALTER TABLE pd AUTO_INCREMENT = 50", "OK:0");
    t("INSERT INTO pd (v) VALUES ('d')", "OK:1");
    t("SELECT id FROM pd WHERE v = 'd'", "50");
    t("ALTER TABLE pd COMMENT = 'prova', ENGINE = InnoDB, DEFAULT CHARSET = utf8mb4, ROW_FORMAT = DYNAMIC", "OK:0");
    t("SELECT TABLE_COMMENT FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pd'", "prova");
    t("ALTER TABLE pd CONVERT TO CHARACTER SET utf8mb4 COLLATE utf8mb4_bin", "OK:0");
    t("ALTER TABLE pd ADD w INT, ALGORITHM = INPLACE, LOCK = NONE", "OK:0");
    t("ALTER TABLE pd MODIFY v VARCHAR(5) AUTO_INCREMENT", "ERR:");             // non intera e non una chiave
    t("ALTER TABLE pd MODIFY w INT AUTO_INCREMENT", "ERR:");                    // una sola, e deve essere una chiave
    t("ALTER TABLE pd MODIFY id INT NOT NULL", "OK:0");                         // MODIFY senza AUTO_INCREMENT lo toglie
    t("INSERT INTO pd (v) VALUES ('e')", "ERR:");
    t("DROP TABLE pd", "OK:0");
    // MODIFY / CHANGE ridefiniscono la colonna come in MySQL (Adminer manda sempre la definizione intera): COMMENT
    // impostato o tolto, AFTER x / FIRST la spostano; i vincoli seguono la colonna
    t("CREATE TABLE mc (id INT PRIMARY KEY, a VARCHAR(5) COMMENT 'uno', b INT UNIQUE, c INT)", "OK:0");
    t("INSERT INTO mc VALUES (1, 'x', 2, 3)", "OK:1");
    t("ALTER TABLE mc MODIFY a VARCHAR(10) COMMENT 'due' AFTER c", "OK:0");
    t("SELECT * FROM mc", "1|2|3|x");
    t("SELECT GROUP_CONCAT(CONCAT(COLUMN_NAME, ':', COLUMN_COMMENT) ORDER BY ORDINAL_POSITION) FROM information_schema.COLUMNS "
      "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'mc'", "id:,b:,c:,a:due");
    t("ALTER TABLE mc CHANGE c cc BIGINT FIRST", "OK:0");
    t("SELECT * FROM mc", "3|1|2|x");
    t("INSERT INTO mc (id, b) VALUES (2, 2)", "ERR:");                       // UNIQUE su b ancora controllato
    t("INSERT INTO mc (id, b) VALUES (1, 5)", "ERR:");                       // e la chiave primaria su id
    t("ALTER TABLE mc MODIFY a VARCHAR(10)", "OK:0");
    t("SELECT COLUMN_COMMENT FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'mc' AND COLUMN_NAME = 'a'", "");
    t("ALTER TABLE mc MODIFY a VARCHAR(10) AFTER nope", "ERR:Unknown column 'nope'");
    t("SELECT cc, id, b, a FROM mc", "3|1|2|x");
    t("DROP TABLE mc", "OK:0");
    // P3.13 (Adminer): ROUTINES.DTD_IDENTIFIER e i parametri delle routine in PARAMETERS, come MySQL (la riga 0 di
    // una funzione è il tipo restituito, senza nome e senza modo)
    t("CREATE PROCEDURE rp(IN n VARCHAR(40), INOUT p DECIMAL(8,2), OUT k INT) BEGIN SET k = 1; END", "OK:0");
    t("CREATE FUNCTION rf(x INT, `y z` TEXT) RETURNS VARCHAR(10) DETERMINISTIC RETURN 'a'", "OK:0");
    t("SELECT ROUTINE_NAME, ROUTINE_TYPE, IFNULL(DTD_IDENTIFIER, '-') FROM information_schema.ROUTINES "
      "WHERE ROUTINE_SCHEMA = DATABASE() AND ROUTINE_NAME IN ('rp', 'rf') ORDER BY 1", "rf|FUNCTION|varchar(10);rp|PROCEDURE|-");
    t("SELECT ORDINAL_POSITION, IFNULL(PARAMETER_MODE, '-'), IFNULL(PARAMETER_NAME, '-'), DATA_TYPE, DTD_IDENTIFIER, "
      "IFNULL(COLLATION_NAME, '-'), ROUTINE_TYPE FROM information_schema.PARAMETERS WHERE SPECIFIC_SCHEMA = DATABASE() "
      "AND SPECIFIC_NAME IN ('rp', 'rf') ORDER BY SPECIFIC_NAME, ORDINAL_POSITION",
      "0|-|-|varchar|varchar(10)|utf8mb4_bin|FUNCTION;1|-|x|int|int|-|FUNCTION;2|-|y z|text|text|utf8mb4_bin|FUNCTION;"
      "1|IN|n|varchar|varchar(40)|utf8mb4_bin|PROCEDURE;2|INOUT|p|decimal|decimal(8,2)|-|PROCEDURE;3|OUT|k|int|int|-|PROCEDURE");
    // ROUTINES come in MySQL: ROUTINE_DEFINITION è solo il corpo, le caratteristiche nelle loro colonne,
    // EXTERNAL_LANGUAGE (Adminer); SHOW CREATE ridà il testo intero
    t("CREATE FUNCTION rg(a INT) RETURNS INT DETERMINISTIC READS SQL DATA SQL SECURITY INVOKER COMMENT 'doppio' RETURN a * 2", "OK:0");
    t("SELECT ROUTINE_NAME, ROUTINE_DEFINITION, IS_DETERMINISTIC, SQL_DATA_ACCESS, SECURITY_TYPE, ROUTINE_COMMENT, EXTERNAL_LANGUAGE "
      "FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = DATABASE() AND ROUTINE_NAME IN ('rp', 'rf', 'rg') ORDER BY 1",
      "rf|RETURN 'a'|YES|CONTAINS SQL|DEFINER||SQL;rg|RETURN a * 2|YES|READS SQL DATA|INVOKER|doppio|SQL;"
      "rp|BEGIN SET k = 1; END|NO|CONTAINS SQL|DEFINER||SQL");
    t("SHOW CREATE FUNCTION rg", "rg||CREATE FUNCTION `rg`(a INT) RETURNS INT DETERMINISTIC READS SQL DATA SQL SECURITY INVOKER COMMENT 'doppio' RETURN a * 2|utf8mb4|utf8mb4_general_ci|utf8mb4_general_ci");
    t("SELECT rg(4)", "8");
    t("DROP FUNCTION rg", "OK:0");
    // un corpo tagliato al primo ';' (client che dividono il testo senza DELIMITER): il messaggio parla del blocco,
    // non di un trigger
    t("CREATE PROCEDURE rcut() BEGIN SELECT 1", "ERR:Expected ';' after the statement in the BEGIN ... END block");
    t("CREATE PROCEDURE rcut2() BEGIN SELECT 1;", "ERR:Expected END to close the BEGIN ... END block");
    t("CREATE PROCEDURE rcol(IN n VARCHAR(10) COLLATE 'utf8mb4_bin', m CHAR(2) CHARACTER SET utf8mb4, OUT u INT UNSIGNED) BEGIN END", "OK:0");
    t("SELECT GROUP_CONCAT(DTD_IDENTIFIER ORDER BY ORDINAL_POSITION SEPARATOR ' / ') FROM information_schema.PARAMETERS "
      "WHERE SPECIFIC_SCHEMA = DATABASE() AND SPECIFIC_NAME = 'rcol'", "varchar(10) / char(2) / int unsigned");
    t("DROP PROCEDURE rcol", "OK:0");
    t("DROP PROCEDURE rp", "OK:0");
    t("DROP FUNCTION rf", "OK:0");
    // P3.12: più di 32 argomenti (WordPress post__in: ORDER BY FIELD(ID, ...); prima "Too many function arguments",
    // e oltre il 32° FIELD li ignorava)
    t("SELECT FIELD(35, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40), GREATEST(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40), LEAST(40,39,38,37,36,35,34,33,32,31,30,29,28,27,26,25,24,23,22,21,20,19,18,17,16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1), ELT(40, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40), COALESCE(NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,7)", "35|40|1|40|7");
    t("SELECT JSON_LENGTH(JSON_ARRAY(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40)), (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34) = (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34)", "40|1");
    t("CREATE TABLE fpo (ID INT PRIMARY KEY)", "OK:0");
    t("INSERT INTO fpo VALUES (3), (17), (40), (1)", "OK:4");
    t("SELECT ID FROM fpo WHERE ID IN (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40) ORDER BY FIELD(fpo.ID, 40,39,38,37,36,35,34,33,32,31,30,29,28,27,26,25,24,23,22,21,20,19,18,17,16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1)", "40;17;3;1");
    t("DROP TABLE fpo", "OK:0");
    t("SHOW CREATE DATABASE wp", "#1");
    t("SHOW DATABASES LIKE 'w%'", "wp");
    t("SHOW ENGINES", "#1");
    t("SHOW PRIVILEGES", "#29");  // P3.13: la pagina utente di Adminer elenca i privilegi da qui
    t("SHOW COLLATION LIKE 'utf8mb4_general%'", "#1");
    t("SHOW WARNINGS", "#0");

    // ── INSERT di MySQL ──
    t("CREATE TABLE o (option_id bigint unsigned NOT NULL auto_increment, option_name varchar(191) NOT NULL default '', "
      "option_value longtext NOT NULL, autoload varchar(20) NOT NULL DEFAULT 'yes', PRIMARY KEY (option_id), UNIQUE KEY option_name (option_name))", "OK:0");
    t("INSERT INTO o (option_name, option_value) VALUES ('a', '1') ON DUPLICATE KEY UPDATE option_value = VALUES(option_value)", "OK:1");
    t("INSERT INTO `o` (`option_name`, `option_value`, `autoload`) VALUES ('a', '2', 'no') ON DUPLICATE KEY UPDATE `option_name` = VALUES(`option_name`), `option_value` = VALUES(`option_value`), `autoload` = VALUES(`autoload`)", "OK:2");
    t("SELECT option_id, option_value, autoload FROM o", "1|2|no");
    t("INSERT INTO o (option_name, option_value) VALUES ('a', 'x'), ('b', 'y') AS n ON DUPLICATE KEY UPDATE option_value = CONCAT(o.option_value, n.option_value)", "OK:3");
    t("SELECT option_name, option_value FROM o ORDER BY option_name", "a|2x;b|y");
    t("INSERT IGNORE INTO o (option_name, option_value) VALUES ('a', 'dup'), ('c', 'z')", "OK:1");
    // righe di soli default: () VALUES (), VALUES (), più righe, DEFAULT VALUES
    t("CREATE TABLE visits (id INT AUTO_INCREMENT PRIMARY KEY, n INT DEFAULT 7, at DATETIME DEFAULT CURRENT_TIMESTAMP)", "OK:0");
    t("INSERT INTO visits () VALUES ()", "OK:1");
    t("INSERT INTO visits VALUES (), ()", "OK:2");
    t("INSERT INTO visits DEFAULT VALUES", "OK:1");
    t("SELECT COUNT(*), MAX(id), MIN(n), COUNT(at) FROM visits", "4|4|7|4");
    t("INSERT INTO visits () VALUES (1)", "ERR:Column count");
    t("REPLACE INTO o (option_name, option_value) VALUES ('c', 'new')", "OK:2");
    t("INSERT INTO o SET option_name = 'd', option_value = 'set'", "OK:1");
    t("SELECT option_name, option_value FROM o ORDER BY option_name", "a|2x;b|y;c|new;d|set");
    t("INSERT INTO o (option_name, option_value) VALUES ('a', 'q')", "ERR:Duplicate");
    t("INSERT INTO o (option_name, option_value) VALUES ('e', 'ok'), ('a', 'boom') ON DUPLICATE KEY UPDATE option_value = 1/0 + NOOO", "ERR:");
    t("SELECT COUNT(*) FROM o WHERE option_name = 'e'", "0");      // tutto o niente

    // ── UPDATE / DELETE con più tabelle, ORDER BY, LIMIT ──
    t("CREATE TABLE p (id INT PRIMARY KEY, n INT)", "OK:0");
    t("CREATE TABLE c (pid INT, v INT)", "OK:0");
    t("INSERT INTO p VALUES (1,0),(2,0),(3,0)", "OK:3");
    t("INSERT INTO c VALUES (1,5),(1,7),(2,1)", "OK:3");
    t("UPDATE p JOIN c ON c.pid = p.id SET p.n = c.v + 100 WHERE c.v > 2", "OK:1");
    t("UPDATE p SET n = n + 1 ORDER BY id DESC LIMIT 2", "OK:2");
    t("SELECT * FROM p ORDER BY id", "1|105;2|1;3|1");
    t("DELETE p, c FROM p JOIN c ON c.pid = p.id WHERE c.v = 1", "OK:2");
    t("SELECT (SELECT COUNT(*) FROM p), (SELECT COUNT(*) FROM c)", "2|2");
    t("DELETE FROM c AS x WHERE x.v = 5", "OK:1");
    t("DELETE FROM p ORDER BY id DESC LIMIT 1", "OK:1");
    t("SELECT id FROM p", "1");
    t("INSERT INTO o (option_name, option_value) VALUES ('_transient_k', 'x'), ('_transient_timeout_k', '100'), ('_transient_j', 'y'), ('_transient_timeout_j', '99999999999')", "OK:4");
    t("DELETE a, b FROM o a, o b WHERE a.option_name LIKE '\\_transient\\_%' AND a.option_name NOT LIKE '\\_transient\\_timeout\\_%' "
      "AND b.option_name = CONCAT('_transient_timeout_', SUBSTRING(a.option_name, 12)) AND b.option_value < 1000", "OK:2");
    t("SELECT option_name FROM o WHERE option_name LIKE '\\_transient%' ORDER BY option_name", "_transient_j;_transient_timeout_j");
    t("DELETE FROM o WHERE option_name REGEXP '^_transient' LIMIT 5", "OK:2");

    // ── SELECT: modificatori, FOUND_ROWS, lock, DISTINCT ──
    t("SELECT SQL_CALC_FOUND_ROWS option_name FROM o ORDER BY option_name LIMIT 1", "a");
    t("SELECT FOUND_ROWS()", "4");
    t("SELECT SQL_NO_CACHE DISTINCTROW autoload FROM o ORDER BY autoload", "no;yes");
    t("SELECT option_name FROM o WHERE option_name = 'a' FOR UPDATE", "a");
    t("SELECT option_name FROM o WHERE option_name = 'a' LOCK IN SHARE MODE", "a");
    t("SELECT DISTINCT autoload FROM o ORDER BY option_id", "ERR:must also appear");   // regola dello standard ...
    db_set_mysql_mode(true);
    t("SELECT DISTINCT autoload FROM o ORDER BY option_id", "no;yes");                 // ... e quella di MySQL
    db_set_mysql_mode(false);
    t("UPDATE o SET autoload = 'off' WHERE option_name = 'b'", "OK:1");
    t("SELECT ROW_COUNT()", "1");
    t("SELECT option_id FROM o WHERE option_id = '1'", "1");     // numero fra apici sulla chiave primaria
    t("SELECT option_id FROM o WHERE option_id IN ('1', '2')", "1;2");

    // ── funzioni ──
    t("SELECT LOCATE('b', 'abc'), INSTR('foobar', 'bar'), LPAD('42', 5, '0'), RPAD('ab', 4, '.'), FIELD('b', 'a', 'b'), FIND_IN_SET('c', 'a,b,c')", "2|4|00042|ab..|2|3");
    t("SELECT SUBSTRING_INDEX('www.mysql.com', '.', 2), SUBSTRING_INDEX('www.mysql.com', '.', -2), SUBSTRING('abcdef' FROM 2 FOR 3), MID('abcdef', 2, 2)", "www.mysql|mysql.com|bcd|bc");
    t("SELECT MD5('hello'), SHA1('abc'), CRC32('hello'), TO_BASE64('hi'), FROM_BASE64('aGk=')", "5d41402abc4b2a76b9719d911017c592|a9993e364706816aba3e25717850c26c9cd0d89d|907060870|aGk=|hi");
    t("SELECT SHA2('abc', 256)", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // P4.30: funzioni mancanti (vettore FIPS-197 per AES-128, PASSWORD di MySQL 5.7)
    t("SELECT LEFT(HEX(AES_ENCRYPT(UNHEX('00112233445566778899AABBCCDDEEFF'), UNHEX('000102030405060708090A0B0C0D0E0F'))), 32)", "69C4E0D86A7B0430D8CDB78070B4C55A");
    t("SELECT AES_DECRYPT(AES_ENCRYPT('segreto', 'chiave'), 'chiave'), AES_DECRYPT(AES_ENCRYPT('segreto', 'chiave'), 'altra') IS NULL", "segreto|1");
    t("SELECT PASSWORD('password')", "*2470C0C06DEE42FD1618BB99005ADCA2EC9D1E19");
    t("SELECT HEX(UUID_TO_BIN('6ccd780c-baba-1026-9564-5b8c656024db')), BIN_TO_UUID(UUID_TO_BIN('6ccd780c-baba-1026-9564-5b8c656024db')), IS_UUID('x'), IS_UUID('6ccd780c-baba-1026-9564-5b8c656024db')", "6CCD780CBABA102695645B8C656024DB|6ccd780c-baba-1026-9564-5b8c656024db|0|1");
    t("SELECT BIN_TO_UUID(UUID_TO_BIN('6ccd780c-baba-1026-9564-5b8c656024db', 1), 1)", "6ccd780c-baba-1026-9564-5b8c656024db");
    t("SELECT HEX(INET6_ATON('10.0.5.9')), INET6_NTOA(INET6_ATON('fdfe::5a55:caff:fefa:9089')), INET6_NTOA(INET6_ATON('10.0.5.9')), IS_IPV4('10.0.5.9'), IS_IPV6('::1'), IS_IPV4('300.1.1.1')", "0A000509|fdfe::5a55:caff:fefa:9089|10.0.5.9|1|1|0");
    t("SELECT BIT_COUNT(29), PERIOD_ADD(202301, 2), PERIOD_DIFF(202303, 202212), FORMAT_BYTES(512), FORMAT_BYTES(1024)", "4|202303|3|512 bytes|1.00 KiB");
    t("SELECT GET_FORMAT(DATE, 'USA'), GET_FORMAT(DATETIME, 'ISO'), NAME_CONST('n', 14), COERCIBILITY('a'), LOAD_FILE('/etc/passwd') IS NULL", "%m.%d.%Y|%Y-%m-%d %H:%i:%s|14|4|1");
    t("SELECT JSON_VALUE('{\"a\": {\"b\": \"x\"}, \"n\": 3}', '$.a.b'), JSON_VALUE('{\"n\": 3}', '$.n'), JSON_VALUE('{\"a\": [1]}', '$.a') IS NULL", "x|3|1");
    t("SELECT JSON_OVERLAPS('[1, 3, 5]', '[2, 5, 7]'), JSON_OVERLAPS('[1, 3]', '[2, 4]'), JSON_OVERLAPS('{\"a\": 1, \"b\": 2}', '{\"b\": 2}'), JSON_OVERLAPS('5', '[5]')", "1|0|1|1");
    t("SELECT LENGTH(RANDOM_BYTES(16)), BENCHMARK(1000, MD5('x'))", "16|0");
    t("SELECT RANDOM_BYTES(0)", "ERR:out of range");
    t("SELECT FORMAT(1234567.891, 2), HEX('AB'), UNHEX('4142'), ASCII('A'), CHAR(72, 105), REPEAT('ab', 3), REVERSE('abc')", "1,234,567.89|4142|AB|65|Hi|ababab|cba");
    t("SELECT GREATEST(3, 9, 1), LEAST('b', 'a'), 7 DIV 2, 7 MOD 4, TRUNCATE(1.239, 2), ROUND(2.5), POW(2, 10)", "9|a|3|3|1.23|3|1024");
    t("SELECT CAST('42abc' AS SIGNED), CAST(12.345 AS DECIMAL(10,2)), CAST('2026-11-13 10:00:00' AS DATE), CONVERT('x', CHAR), CONVERT('y' USING utf8mb4)", "42|12.35|2026-11-13|x|y");
    t("SELECT IF(1 > 2, 'si', 'no'), IFNULL(NULL, 'd'), ISNULL(NULL), COALESCE(NULL, NULL, 3), NULLIF(1, 1)", "no|d|1|3|NULL");
    t("SELECT 'abc123' REGEXP '^[a-z]+[0-9]+$', 'abc' NOT REGEXP 'b', 'ABC' RLIKE 'b', REGEXP_LIKE('Abc', 'abc', 'c')", "1|0|1|0");
    t("SELECT REGEXP_REPLACE('x1y22z', '[0-9]+', '-'), REGEXP_SUBSTR('x1y22z', '[0-9]{2}'), REGEXP_INSTR('abc', 'c')", "x-y-z|22|3");
    t("SELECT 'a' REGEXP '('", "ERR:Invalid regular expression");
    // regex in cache per thread (CR-B9): pattern che cambia a ogni riga, più dei posti in cache, e maiuscole/minuscole
    t("SELECT SUM(CONCAT('k', x % 11) REGEXP CONCAT('^k', x % 11, '$')), SUM(REGEXP_LIKE('K', 'k', IF(x % 2, 'c', 'i'))) "
      "FROM (SELECT 1 AS x UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4 UNION ALL SELECT 5 UNION ALL SELECT 6 "
      "UNION ALL SELECT 7 UNION ALL SELECT 8 UNION ALL SELECT 9 UNION ALL SELECT 10 UNION ALL SELECT 11 UNION ALL SELECT 12) g",
      "12|6");
    t("SELECT TRIM(LEADING '0' FROM '00x0'), TRIM(TRAILING '0' FROM '00x0'), TRIM(BOTH 'x' FROM 'xxaxx'), TRIM('  s  '), POSITION('c' IN 'abcd')", "x0|00x|a|s|3");
    t("SELECT DATE_ADD('2026-02-15', INTERVAL 1 MONTH), DATE_ADD('2026-01-31', INTERVAL 1 MONTH), DATE_SUB('2026-03-01', INTERVAL 1 DAY)", "2026-03-15|2026-02-28|2026-02-28");
    t("SELECT '2026-11-13 08:00:00' + INTERVAL 2 HOUR, INTERVAL 1 DAY + '2026-12-31', DATE_ADD('2026-11-13 05:00:00', INTERVAL '1 1:30' DAY_MINUTE)", "2026-11-13 10:00:00|2027-01-01|2026-11-14 06:30:00");
    t("SELECT DATEDIFF('2026-11-27', '2026-11-13'), TIMESTAMPDIFF(MONTH, '2026-01-15', '2026-04-20'), TIMESTAMPDIFF(HOUR, '2026-01-01', '2026-01-02 06:00:00')", "14|3|30");
    t("SELECT DATE_FORMAT('2026-11-13 08:05:09', '%W %D %M %Y %H:%i:%s %p %j'), DATE_FORMAT('2026-11-13', '%a %b %e %y')", "Friday 13th November 2026 08:05:09 AM 317|Fri Nov 13 26");
    t("SELECT STR_TO_DATE('13/11/2026 08:05', '%d/%m/%Y %H:%i'), STR_TO_DATE('November 5 2026', '%M %e %Y'), STR_TO_DATE('x', '%Y')", "2026-11-13 08:05:00|2026-11-05|NULL");
    // T2: gli specificatori e le unità che la suite non toccava (righe trovate con tools/coverage.py --missed)
    t("SELECT DATE_FORMAT('2026-11-13 15:04:05.123456', '%m %c %d %k %h %l %f %T %r %w')", "11 11 13 15 03 3 123456 15:04:05 03:04:05 PM 5");
    t("SELECT DATE_FORMAT('2026-11-13', '%U %u %V %v %X %x %q%%'), DATE_FORMAT('20261113', '%Y-%m-%d'), DATE_FORMAT('20261113150405', '%T')", "45 46 45 46 2026 2026 q%|2026-11-13|15:04:05");
    t("SELECT STR_TO_DATE('2026-11-13 03:04:05 PM', '%Y-%m-%d %h:%i:%s %p'), STR_TO_DATE('2026 317', '%Y %j'), STR_TO_DATE('Fri 13 Nov 2026 15:04:05', '%a %d %b %Y %T')", "2026-11-13 15:04:05|2026-11-13|2026-11-13 15:04:05");
    t("SELECT STR_TO_DATE('2026', '%Q'), STR_TO_DATE('2026 XX', '%Y %p'), STR_TO_DATE('Foo 2026', '%M %Y'), STR_TO_DATE('2026-x', '%Y-%%')", "NULL|NULL|NULL|NULL");
    t("SELECT DATE_ADD('2026-11-13 00:00:00', INTERVAL '1:02:03' HOUR_SECOND), DATE_ADD('2026-11-13', INTERVAL '2-3' YEAR_MONTH), DATE_ADD('2026-11-13 00:00:00', INTERVAL '1 2' DAY_HOUR)", "2026-11-13 01:02:03|2029-02-13|2026-11-14 02:00:00");
    t("SELECT DATE_ADD('2026-11-13 00:00:00', INTERVAL '1 1:1:1' DAY_SECOND), DATE_ADD('2026-11-13 00:00:00', INTERVAL '1:30' HOUR_MINUTE), DATE_ADD('2026-11-13 00:00:00', INTERVAL '2:30' MINUTE_SECOND)", "2026-11-14 01:01:01|2026-11-13 01:30:00|2026-11-13 00:02:30");
    t("SELECT DATE_ADD('2026-11-13', INTERVAL 2 WEEK), DATE_ADD('2026-11-13', INTERVAL 1 QUARTER), DATE_SUB('2026-11-13', INTERVAL 1 YEAR), DATE_ADD('2026-11-13 00:00:00', INTERVAL 90 MINUTE)", "2026-11-27|2027-02-13|2025-11-13|2026-11-13 01:30:00");
    t("SELECT DATE_ADD('2026-11-13 00:00:00', INTERVAL 1.5 SECOND), DATE_SUB('2026-11-13 00:00:00', INTERVAL 1.25 SECOND), DATE_ADD('2026-11-13 00:00:00.999999', INTERVAL 1 MICROSECOND), DATE_SUB('2026-11-13 00:00:01', INTERVAL 1 MICROSECOND)",
      "2026-11-13 00:00:01.500000|2026-11-12 23:59:58.750000|2026-11-13 00:00:01|2026-11-13 00:00:00.999999");
    t("SELECT EXTRACT(YEAR FROM '2026-11-13'), EXTRACT(YEAR_MONTH FROM '2026-11-13'), YEAR('2026-11-13'), MONTH('2026-11-13'), DAYOFWEEK('2026-11-13'), WEEKDAY('2026-11-13')", "2026|202611|2026|11|6|4");
    t("SELECT WEEK('2026-11-13'), WEEK('2026-11-13', 3), YEARWEEK('2026-01-01'), QUARTER('2026-11-13'), LAST_DAY('2026-02-10'), DAYNAME('2026-11-13'), MONTHNAME('2026-11-13')", "45|46|202552|4|2026-02-28|Friday|November");
    t("SELECT UNIX_TIMESTAMP(FROM_UNIXTIME(1700000000)), FROM_UNIXTIME(0, '%Y') >= '1969', TO_DAYS('2026-11-13') - TO_DAYS('2026-11-12'), SEC_TO_TIME(3661), TIME_TO_SEC('01:01:01')", "1700000000|1|1|01:01:01|3661");
    t("SELECT DATE('2026-11-13 10:20:30'), TIME('2026-11-13 10:20:30'), HOUR('10:20:30'), MAKEDATE(2026, 32)", "2026-11-13|10:20:30|10|2026-02-01");
    t("SELECT CURRENT_TIMESTAMP IS NOT NULL, UTC_TIMESTAMP() IS NOT NULL, CURDATE() = CURRENT_DATE, LENGTH(UUID()), CONNECTION_ID() > 0", "1|1|1|36|1");
    t("SELECT USER(), DATABASE(), VERSION() LIKE '8.%', GET_LOCK('x', 1), RELEASE_LOCK('x')", "root@localhost|wp|1|1|1");
    t("SELECT _utf8mb4'testo', BINARY 'x' = 'x', DATE '2026-01-01'", "testo|1|2026-01-01");
    t("SELECT LAST_INSERT_ID(42), LAST_INSERT_ID()", "42|42");
    // T2: funzioni MySQL mai eseguite dalla suite (tools/coverage.py --missed src/query/eval_mysql.c)
    t("SELECT ANY_VALUE(7), ANY_VALUE(NULL), QUOTE('it''s \\\\ x'), QUOTE(NULL), FIELD(NULL, 1), FIELD(9, 1, 2), FIND_IN_SET('z', 'a,b')", "7|NULL|'it\\'s \\\\ x'|NULL|0|0|0");
    t("SELECT STRCMP('a', 'b'), STRCMP('b', 'a'), STRCMP('a', 'a'), BIT_LENGTH('abc'), OCTET_LENGTH('abc'), CHARSET('x'), COLLATION('x')", "-1|1|0|24|3|utf8mb4|utf8mb4_general_ci");
    t("SELECT BIN(10), OCT(64), BIN(0), INET_ATON('10.0.0.1'), INET_ATON('300.1.1.1'), INET_NTOA(167772161), INET_NTOA(-1)", "1010|100|0|167772161|NULL|10.0.0.1|NULL");
    t("SELECT RAND(3) = RAND(3), 7 DIV 0, GREATEST('b', 'c', 'a'), LEAST(3, 1, 2), TRUNCATE(-1.239, 2), TRUNCATE(1234.5, -2), TRUNCATE(CAST(1.239 AS DECIMAL(6,3)), 1)", "1|NULL|c|1|-1.23|1200|1.2");
    t("SELECT ROUND(LOG(1), 3), LOG(0), LOG(2, 8), LOG(1, 8), ROUND(ATAN(1), 4), ROUND(ATAN(1, 1), 4), ROUND(ATAN2(0, -1), 4)", "0|NULL|3|NULL|0.7854|0.7854|3.1416");
    t("SELECT MAKETIME(7, 5, 9), FROM_DAYS(740000), ADDDATE('2026-11-13', 3), SUBDATE('2026-11-13', INTERVAL 1 WEEK), ADDDATE('x', 1), TIMEDIFF('10:00:00', '12:30:15'), TIMEDIFF('2026-11-13 01:00:00', '2026-11-12 23:00:00')", "07:05:09|2026-01-19|2026-11-16|2026-11-06|NULL|-02:30:15|02:00:00");
    t("SELECT TIMESTAMPDIFF(MICROSECOND, '2026-11-13 00:00:00', '2026-11-13 00:00:02'), TIMESTAMPDIFF(WEEK, '2026-11-01', '2026-11-20'), DATEDIFF('x', '2026-01-01')", "2000000|2|NULL");
    t("SELECT TIMESTAMPDIFF(FORTNIGHT, '2026-11-01', '2026-11-20')", "ERR:Unknown unit");
    t("SELECT HEX(INET6_ATON('::ffff:1.2.3.4')), INET6_NTOA(INET6_ATON('::ffff:1.2.3.4')), INET6_NTOA(INET6_ATON('::1.2.3.4')), INET6_ATON('1:2:3:4:5:6:7:8:9'), INET6_ATON('12345::'), INET6_ATON('zz')", "00000000000000000000FFFF01020304|::ffff:1.2.3.4|::1.2.3.4|NULL|NULL|NULL");
    t("SELECT FORMAT_PICO_TIME(12), FORMAT_PICO_TIME(1500000), FORMAT_PICO_TIME(90000000000000), GET_FORMAT(TIME, 'EUR'), GET_FORMAT(YEAR, 'USA'), GET_FORMAT(DATE, 'MARS')", "12 ps|1.50 us|1.50 min|%H.%i.%s|NULL|NULL");
    t("SELECT VALIDATE_PASSWORD_STRENGTH('abc'), VALIDATE_PASSWORD_STRENGTH('abcdef'), VALIDATE_PASSWORD_STRENGTH('abcdefgh'), VALIDATE_PASSWORD_STRENGTH('Abcdef1!')", "0|25|50|100");

    // ── GROUP_CONCAT ──
    t("CREATE TABLE g (k INT, v VARCHAR(10), n INT)", "OK:0");
    t("INSERT INTO g VALUES (1,'b',2),(1,'a',1),(2,'c',5),(1,'a',3),(2,NULL,1)", "OK:5");
    t("SELECT k, GROUP_CONCAT(v) FROM g GROUP BY k ORDER BY k", "1|b,a,a;2|c");
    t("SELECT k, GROUP_CONCAT(DISTINCT v ORDER BY v DESC SEPARATOR '|') FROM g GROUP BY k ORDER BY k", "1|b|a;2|c");
    t("SELECT GROUP_CONCAT(v, n ORDER BY n DESC SEPARATOR ';') FROM g WHERE k = 1", "a3;b2;a1");
    t("SELECT GROUP_CONCAT(n ORDER BY v) FROM g", "1,1,3,2,5");                 // NULL per primi, poi a (a parità le righe), b, c
    t("SELECT GROUP_CONCAT(n ORDER BY v DESC, n) FROM g", "5,2,1,3,1");
    t("SELECT GROUP_CONCAT(v) FROM g WHERE k = 99", "NULL");

    // P4.31: sintassi MySQL minore
    t("SELECT 'Robert' SOUNDS LIKE 'Rupert', 'Robert' SOUNDS LIKE 'Alice', 2 MEMBER OF ('[1, 2, 3]'), 7 MEMBER OF ('[1, 2, 3]'), 'a' MEMBER OF ('[\"a\"]')", "1|0|1|0|1");
    t("SELECT COUNT(*) FROM g a STRAIGHT_JOIN g b ON a.n = b.n", "7");
    // join tra parentesi come in SHOW CREATE VIEW di MariaDB
    t("SELECT COUNT(*) FROM (`g` `a` join `g` `b` on(`a`.`n` = `b`.`n`))", "7");
    t("SELECT COUNT(*) FROM ((g a JOIN g b ON a.n = b.n) LEFT JOIN g c ON c.k = 99) WHERE a.k = 1", "4");
    t("SELECT COUNT(*) FROM (g a JOIN g b ON a.n = b.n WHERE a.k = 1", "ERR:Expected ')' after the joins in FROM");
    t("BEGIN", "OK:0");
    t("INSERT INTO g VALUES (9, 'z', 9)", "OK:1");
    t("COMMIT AND CHAIN", "OK:0");                                          // la transazione successiva è già aperta
    t("INSERT INTO g VALUES (9, 'y', 9)", "OK:1");
    t("ROLLBACK WORK AND NO CHAIN", "OK:0");
    t("SELECT v FROM g WHERE k = 9", "z");
    t("DELETE FROM g WHERE k = 9", "OK:1");
    t("COMMIT RELEASE", "ERR:not supported");
    t("COMMIT AND NO CHAIN NO RELEASE", "OK:0");
    t("DO 1 + 1, SLEEP(0)", "OK:0");                                       // DO: si valuta, il risultato si butta
    t("DO @do_v := 5", "OK:0");
    t("SELECT @do_v", "5");
    t("DO nope_fn(1)", "ERR:Unknown function");
    t("CREATE TABLE ck1 (a INT, b VARCHAR(10))", "OK:0");
    t("CREATE TABLE ck2 (a INT, b VARCHAR(10))", "OK:0");
    t("CREATE TABLE ck3 (a INT)", "OK:0");
    t("INSERT INTO ck1 VALUES (1, 'x'), (2, NULL)", "OK:2");
    t("INSERT INTO ck2 VALUES (2, NULL), (1, 'x')", "OK:2");
    t("CHECKSUM TABLE ck3, nope", "wp.ck3|0;wp.nope|NULL");                 // vuota: 0, che non c'è: NULL
    t("CHECKSUM TABLE ck1, ck2 EXTENDED", "#2");
    t("ANALYZE TABLE ck1 UPDATE HISTOGRAM ON a", "ERR:Histograms");
    t("DROP TABLE ck1, ck2, ck3", "OK:0");
    t("PURGE BINARY LOGS TO 'binlog.000001'", "ERR:not using binary logging");
    t("PURGE MASTER LOGS BEFORE NOW()", "ERR:not using binary logging");
    t("RESET MASTER", "ERR:not using binary logging");
    t("PURGE BINARY LOGS", "ERR:");
    t("PURGE LOGS TO 'x'", "ERR:");

    // ── collation _ci: confronti senza maiuscole (solo per le tabelle create con una collation _ci) ──
    t("CREATE TABLE u (login VARCHAR(60) NOT NULL, nome VARCHAR(30), PRIMARY KEY (login), UNIQUE KEY em (nome)) DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_520_ci", "OK:0");
    t("INSERT INTO u VALUES ('Admin', 'Anna'), ('bob', 'Bruno')", "OK:2");
    t("SELECT login FROM u WHERE login = 'admin'", "Admin");                 // chiave primaria (indice)
    t("SELECT login FROM u WHERE nome = 'ANNA'", "Admin");                   // indice UNIQUE
    t("SELECT login FROM u WHERE UPPER(login) = 'BOB' AND login = 'BOB'", "bob");
    t("INSERT INTO u VALUES ('ADMIN', 'x')", "ERR:Duplicate");               // come MySQL: stessa chiave
    t("INSERT INTO u VALUES ('carla', 'bruno')", "ERR:Duplicate");
    t("INSERT INTO u VALUES ('carla', 'Carla'), ('Dario', 'dario')", "OK:2");
    t("SELECT login FROM u ORDER BY login", "Admin;bob;carla;Dario");        // ordine senza maiuscole
    t("SELECT login FROM u WHERE login IN ('ADMIN', 'DARIO') ORDER BY login", "Admin;Dario");
    t("SELECT login FROM u WHERE login IN (SELECT UPPER(login) FROM u WHERE login < 'c') ORDER BY login", "Admin;bob");
    t("CREATE TABLE ux (k VARCHAR(10)) COLLATE utf8mb4_general_ci", "OK:0");
    t("INSERT INTO ux VALUES ('a'), ('A'), ('b'), ('B'), ('b')", "OK:5");
    t("SELECT COUNT(*) FROM (SELECT DISTINCT k FROM ux) AS d", "2");
    t("SELECT LOWER(k), COUNT(*) FROM ux GROUP BY k ORDER BY k", "a|2;b|3");
    t("SELECT COUNT(*) FROM ux JOIN u ON u.login = ux.k", "0");
    t("SELECT MIN(k) = 'a', MAX(k) = 'B' FROM ux", "1|1");
    t("CREATE TABLE cs (k VARCHAR(10) PRIMARY KEY)", "OK:0");                // SegVault: distingue le maiuscole
    t("INSERT INTO cs VALUES ('a'), ('A')", "OK:2");
    t("SELECT k FROM cs WHERE k = 'a'", "a");
    t("SELECT COUNT(DISTINCT k) FROM cs", "2");

    // ── LIKE: \ protegge % e _ come in MySQL e PostgreSQL ──
    t("SELECT 'a_b' LIKE 'a\\_b', 'axb' LIKE 'a\\_b', '50%' LIKE '50\\%', 'a\\\\b' LIKE 'a\\\\\\\\b'", "1|0|1|1");

    // ── lettere non ASCII: UPPER / LOWER, LIKE e collation _ci (prima solo ASCII: UPPER('città') = 'CITTà') ──
    t("SELECT UPPER('città perché ÿ'), LOWER('ÀÈÉÌÒÙ ΑΒΓ ДЖ')", "CITTÀ PERCHÉ Ÿ|àèéìòù αβγ дж");
    t("SELECT 'à' LIKE '_', 'àb' LIKE '_b', 'xày' LIKE '%À%'", "1|1|1");                 // _ è un carattere, non un byte
    t("CREATE TABLE ci8 (k VARCHAR(20) PRIMARY KEY, n INT) COLLATE utf8mb4_unicode_ci", "OK:0");
    t("INSERT INTO ci8 VALUES ('Città', 1), ('ÉCOLE', 2)", "OK:2");
    t("SELECT n FROM ci8 WHERE k = 'CITTÀ'", "1");                                      // chiave primaria (indice)
    t("SELECT n FROM ci8 WHERE k = 'école'", "2");
    t("INSERT INTO ci8 VALUES ('città', 3)", "ERR:Duplicate");
    t("SELECT LOWER(k), COUNT(*) FROM (SELECT k FROM ci8 UNION ALL SELECT 'CITTÀ') x GROUP BY k ORDER BY 1", "città|1;città|1;école|1");
    t("SELECT n FROM ci8 WHERE k = 'citta'", "1");                                     // _ci di MySQL: anche senza accenti
    t("INSERT INTO ci8 VALUES ('Ecole', 4)", "ERR:Duplicate");
    t("SELECT COUNT(DISTINCT k), COUNT(*) FROM (SELECT k FROM ci8 UNION ALL SELECT k FROM ci8) x", "2|4");
    t("SELECT UPPER('€ è 😀'), 'x€y' LIKE 'x_y', LENGTH(UPPER('€'))", "€ È 😀|1|3");      // caratteri di 3-4 byte intatti

    // ── P4.6: LOAD DATA [LOCAL] INFILE ──
    {
        char p[400];
        t("SELECT @@local_infile", "ON");
        // query d'avvio di Connector/J: passa dal motore perché chiede @@transaction_isolation
        t("SELECT @@init_connect, @@transaction_isolation, @@net_buffer_length, @@query_cache_type, @@tx_read_only",
          "|REPEATABLE-READ|16384|OFF|0");
        t("CREATE TABLE lt (id INT PRIMARY KEY, nome VARCHAR(20), n INT)", "OK:0");
        snprintf(p, sizeof(p), "%s/load1.tsv", dir);
        write_file(p, "1\tAda\t\\N\n2\tBob\t42\n");
        char q[700];
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE lt", p);
        t(q, "OK:2");
        t("SELECT id, nome, n FROM lt ORDER BY id", "1|Ada|NULL;2|Bob|42");

        // FIELDS / ENCLOSED: virgolette doppie, virgola dentro il campo, escape
        t("CREATE TABLE lc (id INT PRIMARY KEY, nome VARCHAR(40), nota TEXT)", "OK:0");
        snprintf(p, sizeof(p), "%s/load2.csv", dir);
        write_file(p, "3,\"A \"\"B\"\"\",\"x,y\"\n4,\"riga\\ndue\",\"a\\tb\"\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE lc FIELDS TERMINATED BY ',' ENCLOSED BY '\"'", p);
        t(q, "OK:2");
        t("SELECT id, nome, nota FROM lc ORDER BY id", "3|A \"B\"|x,y;4|riga\ndue|a\tb");

        // IGNORE n LINES (intestazione), REPLACE su chiave esistente, colonna fuori dal file via SET
        t("CREATE TABLE lh (id INT PRIMARY KEY, nome VARCHAR(20), creato VARCHAR(10))", "OK:0");
        snprintf(p, sizeof(p), "%s/load3.csv", dir);
        write_file(p, "id;nome\n5;Carla\n6;Dino\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE lh FIELDS TERMINATED BY ';' LINES TERMINATED BY '\\n' IGNORE 1 LINES (id, nome) SET creato = 'test'", p);
        t(q, "OK:2");
        t("SELECT id, nome, creato FROM lh ORDER BY id", "5|Carla|test;6|Dino|test");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' REPLACE INTO TABLE lh FIELDS TERMINATED BY ';' IGNORE 1 LINES (id, nome) SET creato = 'sostituito'", p);
        t(q, "OK:4");                                     // MySQL: REPLACE conta 2 righe per riga sostituita
        t("SELECT id, creato FROM lh ORDER BY id", "5|sostituito;6|sostituito");
        t("SELECT COUNT(*) FROM lh", "2");

        // IGNORE: le righe sbagliate si saltano e restano come avvisi (la riga del file, non "row 1")
        t("CREATE TABLE li (id INT PRIMARY KEY, n INT)", "OK:0");
        snprintf(p, sizeof(p), "%s/load4.csv", dir);
        write_file(p, "1,10\nx,20\n3,abc\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' IGNORE INTO TABLE li FIELDS TERMINATED BY ','", p);
        t(q, "OK:1");
        t("SHOW COUNT(*) WARNINGS", "2");
        t("SHOW WARNINGS", "Warning|1366|Column 'id' expects an integer, got 'x' at row 2;Warning|1366|Column 'n' expects an integer, got 'abc' at row 3");
        t("SELECT id, n FROM li ORDER BY id", "1|10");
        // senza IGNORE la stessa riga ferma lo statement con la riga del file
        t("DELETE FROM li", "OK:1");
        write_file(p, "1,10\nx,20\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE li FIELDS TERMINATED BY ','", p);
        t(q, "ERR:Error at row 2");
        t("SELECT COUNT(*) FROM li", "0");
        // il valore non valido corretto senza strict lascia l'avviso con la riga giusta (la tabella è vuota:
        // lo statement fallito è stato annullato)
        t("SET SESSION sql_mode = 'NO_ENGINE_SUBSTITUTION'", "OK:0");
        t("DELETE FROM li", "OK:0");
        snprintf(p, sizeof(p), "%s/load5.csv", dir);
        write_file(p, "7,10\n8,abc\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE li FIELDS TERMINATED BY ','", p);
        t(q, "OK:2");
        t("SHOW WARNINGS", "Warning|1366|Incorrect integer value: 'abc' for column 'n' at row 2");
        t("SELECT id, n FROM li ORDER BY id", "7|10;8|0");
        t("SET SESSION sql_mode = DEFAULT", "OK:0");

        // errori: file assente, campi mancanti, troppi campi, tabella inesistente
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s/nope.csv' INTO TABLE li", dir);
        t(q, "ERR:not found");
        snprintf(p, sizeof(p), "%s/load6.csv", dir);
        write_file(p, "1,2,3\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE li FIELDS TERMINATED BY ','", p);
        t(q, "ERR:truncated");
        write_file(p, "1\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE li FIELDS TERMINATED BY ','", p);
        t(q, "ERR:doesn't contain data for all columns");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE no_such_table", p);
        t(q, "ERR:Table not found");
        // STARTING BY: le righe senza prefisso si saltano, il prefisso non entra nei campi
        t("CREATE TABLE ls (id INT PRIMARY KEY, nome VARCHAR(10))", "OK:0");
        snprintf(p, sizeof(p), "%s/load7.tsv", dir);
        write_file(p, ">1\tAda\nignorami\n>2\tEva\n");
        snprintf(q, sizeof(q), "LOAD DATA LOCAL INFILE '%s' INTO TABLE ls LINES STARTING BY '>'", p);
        t(q, "OK:2");
        t("SELECT id, nome FROM ls ORDER BY id", "1|Ada;2|Eva");
    }

    // ── P3.12: nomi fino a 64 caratteri (anche accentati, 2 byte l'uno) e alias fino a 256, come MySQL ──
    {
        char n64[80], n65[80], acc[200], al[300], q[2048], exp[1024];
        memset(n64, 'a', 64); n64[64] = '\0';
        memset(n65, 'b', 65); n65[65] = '\0';
        acc[0] = '\0';
        for (int i = 0; i < 64; i++) strcat(acc, "\xc3\xa8");           // 64 volte "è": 128 byte
        memset(al, 'x', 256); al[256] = '\0';
        t("USE wp", "OK:0");
        snprintf(q, sizeof(q), "CREATE TABLE %s (%s INT PRIMARY KEY, `%s` INT, INDEX %s (`%s`))", n64, n64, acc, n64, acc);
        t(q, "OK:0");
        snprintf(q, sizeof(q), "INSERT INTO %s VALUES (1, 2)", n64);
        t(q, "OK:1");
        snprintf(q, sizeof(q), "SELECT `%s` FROM %s WHERE %s = 1", acc, n64, n64);
        t(q, "2");
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_NAME = '%s'", n64);
        t(q, "1");
        snprintf(q, sizeof(q), "CREATE TABLE `%s` (id INT)", acc);
        t(q, "OK:0");
        snprintf(q, sizeof(q), "DROP TABLE `%s`", acc);
        t(q, "OK:0");
        // due nomi lunghi con lo stesso inizio restano due tabelle distinte
        snprintf(q, sizeof(q), "CREATE TABLE %.63sz (id INT)", n64);
        t(q, "OK:0");
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = 'wp' AND TABLE_NAME LIKE 'aaaaaaaaaa%%'");
        t(q, "2");
        snprintf(q, sizeof(q), "DROP TABLE %.63sz", n64);
        t(q, "OK:0");
        // 65 caratteri: rifiutato, anche se accentati entrerebbero nei byte
        snprintf(q, sizeof(q), "CREATE TABLE %s (id INT)", n65);
        t(q, "ERR:too long");
        snprintf(q, sizeof(q), "CREATE TABLE `%s\xc3\xa8` (id INT)", acc);
        t(q, "ERR:is too long");
        snprintf(q, sizeof(q), "ALTER TABLE %s ADD COLUMN %s INT", n64, n65);
        t(q, "ERR:too long");
        // alias di 256 caratteri
        snprintf(q, sizeof(q), "SELECT 1 AS %s", al);
        names(q, al);
        snprintf(q, sizeof(q), "SELECT 1 AS %sx", al);
        t(q, "ERR:too long");
        // un permesso su una tabella dal nome lungo resta dopo il riavvio
        t("CREATE USER 'lungo'@'%' IDENTIFIED BY 'pwpw1'", "OK:0");
        snprintf(q, sizeof(q), "GRANT SELECT ON wp.%s TO 'lungo'@'%%'", n64);
        t(q, "OK:0");
        snprintf(exp, sizeof(exp), "GRANT SELECT ON `wp`.`%s` TO lungo", n64);
        db_shutdown();
        if (!db_init(dir)) { printf("re-init failed\n"); return 1; }
        t("USE wp", "OK:0");
        tests++;
        QueryResult* r = db_execute("SHOW GRANTS FOR 'lungo'@'%'");
        bool found = false;
        for (int i = 0; r && r->success && i < r->num_rows; i++) if (strstr(r->rows[i].cells[0].value, exp)) found = true;
        if (!found) { failed++; printf("FAIL %d: grant on a 64-character table not kept after restart (%s)\n", tests, r ? r->error : "null"); }
        db_result_free(r);
        snprintf(q, sizeof(q), "SELECT `%s` FROM %s", acc, n64);
        t(q, "2");
    }

    // P4.26: più opzioni di tabella, indici INVISIBLE, RENAME INDEX, ALTER INDEX, ADD INDEX su più colonne
    t("CREATE TABLE vis (id INT PRIMARY KEY, a INT, b INT, KEY kb (b) INVISIBLE)", "OK:0");
    t("ALTER TABLE vis ENGINE=InnoDB ROW_FORMAT=DYNAMIC", "OK:0");
    t("ALTER TABLE vis ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci", "OK:0");
    t("INSERT INTO vis VALUES (1,1,1),(2,2,2),(3,3,3)", "OK:3");
    t("ALTER TABLE vis ADD INDEX ab (a, b) INVISIBLE", "OK:0");
    t("SELECT INDEX_NAME, SEQ_IN_INDEX, IS_VISIBLE FROM information_schema.STATISTICS WHERE TABLE_NAME='vis' ORDER BY INDEX_NAME, SEQ_IN_INDEX",
      "PRIMARY|1|YES;ab|1|NO;ab|2|NO;kb|1|NO");
    t("EXPLAIN SELECT * FROM vis WHERE a = 2", "1|Table scan|vis (about 3 rows)|3;2|Filter|WHERE a = 2 (on vis, before the joins)|1;3|Projection|id, a, b|1");
    t("ALTER TABLE vis ALTER INDEX ab VISIBLE", "OK:0");
    t("EXPLAIN SELECT * FROM vis WHERE a = 2", "1|Index lookup|vis using vis.a (in-memory index)|1;2|Filter|WHERE a = 2 (on vis, before the joins)|1;3|Projection|id, a, b|1");
    t("ALTER TABLE vis ALTER INDEX ab INVISIBLE", "OK:0");
    t("EXPLAIN SELECT * FROM vis WHERE a = 2", "1|Table scan|vis (about 3 rows)|3;2|Filter|WHERE a = 2 (on vis, before the joins)|1;3|Projection|id, a, b|1");
    t("SELECT id FROM vis WHERE a = 2", "2");
    t("ALTER TABLE vis ALTER INDEX ab VISIBLE", "OK:0");
    t("ALTER TABLE vis RENAME INDEX ab TO ab2", "OK:0");
    t("ALTER TABLE vis RENAME KEY ab2 TO kb", "ERR:already exists");
    t("ALTER TABLE vis RENAME INDEX nope TO x", "ERR:Index not found");
    t("ALTER TABLE vis ALTER INDEX PRIMARY INVISIBLE", "ERR:cannot be invisible");
    t("ALTER TABLE vis ALTER INDEX kb HIDDEN", "ERR:Expected VISIBLE or INVISIBLE");
    t("SHOW CREATE TABLE vis", "vis|CREATE TABLE `vis` (\n  `id` int NOT NULL,\n  `a` int,\n  `b` int,\n  PRIMARY KEY (`id`),\n"
      "  KEY `kb` (`b`) /*!80000 INVISIBLE */,\n  KEY `ab2` (`a`, `b`)\n) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci");
    // la visibilità resta dopo il riavvio (catalogo v10) e SHOW CREATE TABLE si rilegge uguale
    db_shutdown();
    if (!db_init(dir)) { printf("re-init failed\n"); return 1; }
    t("USE wp", "OK:0");
    t("SELECT INDEX_NAME, IS_VISIBLE FROM information_schema.STATISTICS WHERE TABLE_NAME='vis' AND SEQ_IN_INDEX=1 ORDER BY INDEX_NAME",
      "PRIMARY|YES;ab2|YES;kb|NO");
    t("CREATE TABLE vis2 (id INT, b INT, KEY kb (b) /*!80000 INVISIBLE */)", "OK:0");
    t("SELECT IS_VISIBLE FROM information_schema.STATISTICS WHERE TABLE_NAME='vis2'", "NO");

    // P4.26: indici funzionali (colonna generata nascosta, la WHERE con la stessa espressione usa l'indice)
    t("CREATE TABLE fx (id INT PRIMARY KEY, a INT, s VARCHAR(20), KEY kl ((LOWER(s))))", "OK:0");
    t("INSERT INTO fx VALUES (1,4,'Ab'),(2,6,'cD')", "OK:2");
    t("CREATE INDEX ka ON fx ((a + 1))", "OK:0");
    t("SELECT * FROM fx ORDER BY id", "1|4|Ab;2|6|cD");
    t("INSERT INTO fx VALUES (3,9,'xY')", "OK:1");
    t("SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_NAME='fx'", "3");
    t("EXPLAIN SELECT id FROM fx WHERE a + 1 = 7", "#3");
    t("SELECT id FROM fx WHERE a + 1 = 7", "2");
    t("SELECT id FROM fx WHERE LOWER(s) = 'xy'", "3");
    t("ALTER TABLE fx ADD INDEX ((a * 3))", "OK:0");
    t("SELECT id FROM fx WHERE a * 3 = 27", "3");
    t("SHOW CREATE TABLE fx", "fx|CREATE TABLE `fx` (\n  `id` int NOT NULL,\n  `a` int,\n  `s` varchar(20),\n  PRIMARY KEY (`id`),\n"
      "  KEY `kl` ((LOWER(s))),\n  KEY `ka` ((a + 1)),\n  KEY `functional_index` ((a * 3))\n) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin");
    t("CREATE UNIQUE INDEX u ON fx ((a * 2))", "ERR:Functional key parts are not supported in UNIQUE");
    t("CREATE INDEX z ON fx ((CAST(s AS CHAR(10) ARRAY)))", "ERR:");
    db_shutdown();
    if (!db_init(dir)) { printf("re-init failed\n"); return 1; }
    t("USE wp", "OK:0");
    t("SELECT id FROM fx WHERE a + 1 = 5", "1");
    t("DROP INDEX ka ON fx", "OK:0");
    t("SELECT * FROM fx ORDER BY id", "1|4|Ab;2|6|cD;3|9|xY");
    t("INSERT INTO fx VALUES (4,1,'q')", "OK:1");
    t("SELECT id FROM fx WHERE a + 1 = 2", "4");

    // P4.28: transazioni, SQL dinamico e GET DIAGNOSTICS nelle procedure
    t("CREATE TABLE acc (id INT PRIMARY KEY, bal INT)", "OK:0");
    t("INSERT INTO acc VALUES (1,100),(2,100)", "OK:2");
    t("CREATE PROCEDURE tr(IN amt INT) BEGIN DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END; "
      "START TRANSACTION; UPDATE acc SET bal = bal - amt WHERE id = 1; UPDATE acc SET bal = bal + amt WHERE id = 2; "
      "IF amt > 100 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'too much'; END IF; COMMIT; END", "OK:0");
    t("CALL tr(10)", "OK:2");
    t("CALL tr(500)", "ERR:too much");
    t("SELECT bal FROM acc ORDER BY id", "90;110");
    t("CREATE PROCEDURE half() BEGIN INSERT INTO acc VALUES (3,0); COMMIT; INSERT INTO acc VALUES (1,0); END", "OK:0");
    t("CALL half()", "ERR:Duplicate");
    t("SELECT COUNT(*) FROM acc", "3");                       // il COMMIT a metà resta
    t("CREATE PROCEDURE rb() BEGIN DELETE FROM acc WHERE id = 3; ROLLBACK; END", "OK:0");
    t("CALL rb()", "OK:1");
    t("SELECT COUNT(*) FROM acc", "2");                       // in autocommit la ROLLBACK non annulla il DELETE
    t("CREATE FUNCTION fc() RETURNS INT BEGIN COMMIT; RETURN 1; END", "OK:0");
    t("SELECT fc()", "ERR:Explicit or implicit commit is not allowed");
    t("CREATE PROCEDURE bw() BEGIN BEGIN WORK; END", "ERR:Use START TRANSACTION inside a routine");
    t("CREATE PROCEDURE dy(IN v INT) BEGIN SET @q = 'INSERT INTO acc VALUES (?, ?)'; SET @a = v; PREPARE s FROM @q; "
      "EXECUTE s USING @a, @a; DEALLOCATE PREPARE s; END", "OK:0");
    t("CALL dy(7)", "OK:1");
    t("SELECT bal FROM acc WHERE id = 7", "7");
    t("CREATE PROCEDURE dd() BEGIN PREPARE s FROM 'DROP TABLE acc'; EXECUTE s; END", "OK:0");
    t("CALL dd()", "ERR:Only SELECT, INSERT, UPDATE, DELETE, CALL and transaction statements can be prepared");
    t("CREATE FUNCTION fd() RETURNS INT BEGIN PREPARE s FROM 'SELECT 1'; RETURN 1; END", "OK:0");
    t("SELECT fd()", "ERR:Dynamic SQL is not allowed in stored function");
    t("CREATE PROCEDURE gd() BEGIN DECLARE m TEXT; DECLARE e INT; DECLARE s CHAR(5); DECLARE n INT DEFAULT 0; "
      "DECLARE CONTINUE HANDLER FOR SQLEXCEPTION BEGIN GET DIAGNOSTICS n = NUMBER; "
      "GET STACKED DIAGNOSTICS CONDITION 1 m = MESSAGE_TEXT, e = MYSQL_ERRNO, s = RETURNED_SQLSTATE; END; "
      "INSERT INTO acc VALUES (1,1); SELECT n, e, s, m; END", "OK:0");
    t("CALL gd()", "1|1062|23000|Duplicate entry '1' for primary key 'id'");
    t("CREATE PROCEDURE gn() BEGIN GET DIAGNOSTICS CONDITION 1 @m = MESSAGE_TEXT; END", "OK:0");
    t("CALL gn()", "ERR:Invalid condition number");
    t("CREATE PROCEDURE gb() BEGIN GET DIAGNOSTICS @a = MESSAGE_TEXT; END", "ERR:Expected NUMBER or ROW_COUNT");

    db_shutdown();
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd)) {}
    if (failed) { printf("MySQL compatibility: %d of %d tests FAILED\n", failed, tests); return 1; }
    printf("OK: %d/%d MySQL compatibility tests passed\n", tests, tests);
    return 0;
}
