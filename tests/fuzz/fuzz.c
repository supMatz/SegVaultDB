// Fuzzer mutazionale (P3.3), senza libFuzzer: da compilare con -fsanitize=address,undefined (make fuzz).
//   ./fuzz TARGET SECONDI [SEED]       TARGET: sql | json | login | page | catalog | exec | http | h2 | smtp |
//                                       htaccess | regex | sqljson | csv | resp | fcgi | wal | binlog | mycmd |
//                                       vhosts | diff | all   (all = tutti tranne diff)
// Parte da input validi (seed qui sotto), li muta (bit, byte, inserimenti, cancellazioni, incroci, parole
// chiave) e li passa al parser. Un errore di memoria o un comportamento indefinito ferma tutto con il
// rapporto del sanitizer; l'input che l'ha causato è in fuzz-crash.bin.
#include "src/query/lexer.h"
#include "src/query/parser.h"
#include "src/server/json.h"
#include "src/server/mysql_wire.h"
#include "src/storage/page.h"
#include "src/table/tuple.h"
#include "src/catalog/schema.h"
#include "src/bridge/db_api.h"
#include "src/server/server.h"
#include "src/server/h2.h"
#include "src/server/mail.h"
#include "src/server/rewrite.h"
#include "src/query/regex.h"
#include "src/query/sqljson.h"
#include "src/app/csv_import.h"
#include "src/server/resp.h"
#include "src/tx/wal.h"
#include "src/tx/binlog.h"
#include "src/app/migrate.h"
#include "src/storage/crc32c.h"
#include <poll.h>
#include <sqlite3.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t g_rng = 88172645463325252ULL;
static uint64_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }
static size_t rn(size_t n) { return n ? (size_t)(rnd() % n) : 0; }

static const char* const SQL_SEEDS[] = {
    "SELECT a, COUNT(*) FROM t WHERE b > 3 AND c LIKE 'x%' GROUP BY a HAVING COUNT(*) > 1 ORDER BY 2 DESC LIMIT 10",
    "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 5) SELECT * FROM r",
    "INSERT INTO t (a, b) VALUES (1, 'x'), (2, X'00C0FF') ON DUPLICATE KEY UPDATE b = VALUES(b)",
    "UPDATE t a JOIN u b ON a.id = b.id SET a.x = b.y WHERE b.z IN (SELECT z FROM v)",
    "CREATE TABLE t (id INT PRIMARY KEY AUTO_INCREMENT, n VARCHAR(20) NOT NULL DEFAULT 'a', CHECK (id > 0), FOREIGN KEY (n) REFERENCES u(n) ON DELETE CASCADE)",
    "SELECT id, ROW_NUMBER() OVER (PARTITION BY a ORDER BY b ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) FROM t",
    "CREATE PROCEDURE p(IN x INT, OUT y INT) BEGIN DECLARE c CURSOR FOR SELECT 1; DECLARE CONTINUE HANDLER FOR NOT FOUND SET y = 0; WHILE x > 0 DO SET x = x - 1; END WHILE; END",
    "SELECT * FROM t, LATERAL (SELECT * FROM u WHERE u.a = t.a LIMIT 1) l, JSON_TABLE('[1,2]', '$[*]' COLUMNS (v INT PATH '$')) j",
    "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN UPDATE SET x = s.x WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.x)",
    "SET @a := 1, @b = (SELECT MAX(x) FROM t); SELECT CASE WHEN @a > 0 THEN 'p' ELSE 'n' END, CAST('1.5' AS DECIMAL(10,2))",
    "ALTER TABLE t ADD COLUMN c INT, DROP COLUMN d, RENAME COLUMN e TO f, ADD INDEX i (a, b)",
    "SELECT 'a\\0b\\Z', 0x41, b'101', _utf8mb4'x' COLLATE utf8mb4_bin, /* c */ 1 -- c\n",
};
static const char* const EXEC_SEEDS[] = {
    "SELECT id, MATCH(b, x) AGAINST('xyz zz') FROM t JOIN u ON u.t_id = t.id WHERE MATCH(b) AGAINST('zz database') ORDER BY 2 DESC",
    "SELECT id FROM t WHERE MATCH(b) AGAINST('+zz -x* \"zz y\" ~a <b >c' IN BOOLEAN MODE)",
    "SELECT MATCH(x) AGAINST('the of is a') + MATCH(x) AGAINST('') FROM u WHERE MATCH(x) AGAINST(x) >= 0",
    "SELECT t.id, a, b, COUNT(u.id) FROM t LEFT JOIN u ON u.t_id = t.id WHERE a >= 10 GROUP BY t.id, a, b ORDER BY 4 DESC, 1",
    "SELECT a, SUM(c) OVER (PARTITION BY a ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW), LAG(b) OVER (ORDER BY id) FROM t",
    "UPDATE t SET a = a + 1, b = CONCAT(b, '!') WHERE id IN (SELECT t_id FROM u WHERE x LIKE '%a%')",
    "DELETE FROM u WHERE t_id = 2 AND x <> 'z'",
    "INSERT INTO t VALUES (4, 40, 'w', 0.25, '2023-05-06', UNHEX('00FF')) ON DUPLICATE KEY UPDATE a = VALUES(a) + 1",
    "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 20) SELECT n, (SELECT b FROM t WHERE id = n) FROM r",
    "SELECT JSON_OBJECT('a', a, 'b', b), HEX(e), LENGTH(e), DATE_ADD(d, INTERVAL 1 MONTH), CAST(c AS DECIMAL(8,3)) FROM t",
    "BEGIN; UPDATE t SET c = c * 2; SAVEPOINT s; DELETE FROM u; ROLLBACK TO s; COMMIT",
    "SELECT * FROM v WHERE n > 1 UNION SELECT id, a FROM t EXCEPT SELECT 1, 1",
    "MERGE INTO t USING (SELECT 5 id, 50 a) s ON t.id = s.id WHEN MATCHED THEN UPDATE SET a = s.a WHEN NOT MATCHED THEN INSERT (id, a) VALUES (s.id, s.a)",
    "SELECT * FROM t, LATERAL (SELECT x FROM u WHERE u.t_id = t.id LIMIT 1) l, JSON_TABLE('[{\"k\":1}]', '$[*]' COLUMNS (k INT PATH '$.k')) j",
    "ALTER TABLE t ADD COLUMN g INT AS (a * 2) STORED; SELECT g FROM t; ALTER TABLE t DROP COLUMN g",
    "CREATE TRIGGER IF NOT EXISTS tr BEFORE INSERT ON u FOR EACH ROW SET NEW.x = UPPER(NEW.x); INSERT INTO u (t_id, x) VALUES (3, 'q')",
    "SELECT a, GROUP_CONCAT(b ORDER BY b SEPARATOR ','), ROUND(AVG(c), 2) FROM t GROUP BY a WITH ROLLUP",
};
static const char* const SQL_WORDS[] = { "SELECT", "FROM", "WHERE", "(", ")", ",", "'", "\"", "`", "--", "/*", "*/", "\\",
    "JOIN", "ON", "UNION", "WITH", "OVER", "CASE", "END", "BEGIN", "(SELECT", "NULL", "IN", "LIMIT", ";", "@", "@@", "?", ":x",
    "X'", "0x", "1e999", "-", "*", "JSON_TABLE(", "COLUMNS(", "PATH", "NESTED", "LATERAL", "RECURSIVE", "PARTITION BY", "COLLATE", "utf8mb4_bin", "BINARY", "INSERT(", "COUNT(DISTINCT", "JSON_ARRAY_INSERT(", "JSON_MERGE_PRESERVE(" };
static const char* const JSON_SEEDS[] = {
    "{\"sql\":\"SELECT ?\",\"params\":[1,\"a\\u0000b\",null,true,-2.5e3],\"database\":\"t\",\"rows\":\"objects\"}",
    "[{\"a\":[1,{\"b\":\"\\ud83d\\ude00\"}]},\"\\\\\\\"\",123456789012345678901234567890]",
};

static void mutate(uint8_t* b, size_t* n, size_t cap, const char* const* words, int nwords, const uint8_t* other, size_t on) {
    int k = 1 + (int)rn(6);
    for (int m = 0; m < k; m++) {
        int op = (int)rn(7);
        if (op == 0 && *n) b[rn(*n)] ^= (uint8_t)(1u << rn(8));                         // bit
        else if (op == 1 && *n) b[rn(*n)] = (uint8_t)rnd();                              // byte
        else if (op == 2 && *n + 1 < cap) {                                              // inserisci byte
            size_t p = rn(*n + 1);
            memmove(b + p + 1, b + p, *n - p); b[p] = (uint8_t)rnd(); (*n)++;
        } else if (op == 3 && *n) {                                                      // cancella un tratto
            size_t p = rn(*n), l = 1 + rn(*n - p < 16 ? *n - p : 16);
            memmove(b + p, b + p + l, *n - p - l); *n -= l;
        } else if (op == 4 && words) {                                                   // parola chiave
            const char* w = words[rn((size_t)nwords)];
            size_t wl = strlen(w), p = rn(*n + 1);
            if (*n + wl + 1 < cap) { memmove(b + p + wl, b + p, *n - p); memcpy(b + p, w, wl); *n += wl; }
        } else if (op == 5 && other && on) {                                             // incrocio con un altro seed
            size_t p = rn(*n + 1), q = rn(on), l = 1 + rn(on - q);
            if (*n + l + 1 < cap) { memmove(b + p + l, b + p, *n - p); memcpy(b + p, other + q, l); *n += l; }
        } else if (op == 6 && *n > 1) {                                                  // duplica un tratto
            size_t p = rn(*n), l = 1 + rn(*n - p < 64 ? *n - p : 64);
            if (*n + l + 1 < cap) { memmove(b + p + l, b + p, *n - p); *n += l; }
        }
    }
}

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec / 1e9; }

static uint8_t g_buf[1 << 16];
static size_t g_n;

// SV_FUZZ_LEAKCHECK=N: ogni N input un controllo delle perdite di LeakSanitizer; alla prima, gli ultimi N input in
// fuzz-leak.txt (uno per riga), da ripassare in un processo nuovo con una bisezione sul loro numero (il rapporto di fine
// processo non dice quale input ha perso memoria)
int __lsan_do_recoverable_leak_check(void) __attribute__((weak));

// il sanitizer sta per fermare il processo: l'input in fuzz-crash.bin
void __sanitizer_set_death_callback(void (*cb)(void)) __attribute__((weak));
static void save_crash(void) {
    FILE* f = fopen("fuzz-crash.bin", "wb");
    if (f) { fwrite(g_buf, 1, g_n, f); fclose(f); }
}
// UBSan senza recover esce senza passare dalla death callback: con abort_on_error arriva come SIGABRT, che salva l'input
const char* __ubsan_default_options(void) { return "abort_on_error=1:print_stacktrace=1"; }
static void on_abort(int sig) { save_crash(); signal(sig, SIG_DFL); raise(sig); }

static void run_sql(void) {
    g_buf[g_n] = 0;
    TokenList* t = lexer_tokenize((const char*)g_buf);
    if (!t) return;
    ParseResult* r = parser_parse(t);
    if (r) parse_result_free(r);
    lexer_free(t);
}
static void run_json(void) {
    char err[128];
    JsonVal* v = json_parse((const char*)g_buf, g_n, err, sizeof(err));
    if (v) json_free(v);
}
static void run_login(void) {
    MwLogin lg;
    (void)mw_parse_login(g_buf, g_n, &lg);
}
static TableSchema* g_tsp;                 // schema per decodificare le righe (schema_new: colonne nel blocco)
#define g_ts (*g_tsp)
static void run_page(void) {
    Page p;
    memset(&p, 0, sizeof(p));
    memcpy(&p, g_buf, g_n < sizeof(p) ? g_n : sizeof(p));
    if (page_validate(&p, p.page_id)) {
        for (uint16_t s = 0; s < p.num_slots; s++) {
            uint16_t len = 0;
            const void* d = page_get_slot(&p, s, &len);
            if (d) { Tuple* tu = tuple_deserialize(d, len, &g_ts); if (tu) tuple_free(tu); }
        }
    }
    page_compact(&p);                                   // anche su una pagina danneggiata: niente scritture fuori
    Tuple* tu = tuple_deserialize(g_buf, g_n, &g_ts);
    if (tu) tuple_free(tu);
}
static void run_catalog(void) {
    FILE* f = fopen("fuzz-catalog.cat", "wb");
    if (!f) return;
    fwrite(g_buf, 1, g_n, f);
    fclose(f);
    Catalog* c = catalog_load("fuzz-catalog.cat");
    if (c) catalog_free(c);
}

// il motore vero: istruzioni mutate su un database di prova (tabelle, indici, viste, trigger, routine)
static const char* const EXEC_SETUP[] = {
    "CREATE DATABASE IF NOT EXISTS f", "USE f",
    "CREATE TABLE IF NOT EXISTS t (id INT PRIMARY KEY, a INT, b VARCHAR(30), c DOUBLE, d DATE, e BLOB)",
    "CREATE TABLE IF NOT EXISTS u (id INT PRIMARY KEY AUTO_INCREMENT, t_id INT, x TEXT, FOREIGN KEY (t_id) REFERENCES t(id) ON DELETE CASCADE)",
    "CREATE INDEX IF NOT EXISTS ta ON t (a)",
    "INSERT IGNORE INTO t VALUES (1, 10, 'x', 1.5, '2025-01-02', X'00C0'), (2, 20, 'y', NULL, NULL, NULL), (3, 10, 'zz', -2, '2024-12-31', 'b')",
    "INSERT IGNORE INTO u (t_id, x) VALUES (1, 'a'), (2, 'b'), (1, 'c')",
    "CREATE OR REPLACE VIEW v AS SELECT a, COUNT(*) n FROM t GROUP BY a",
};
static int g_exec_ready, g_exec_count;
static void exec_setup(void) {
    for (size_t i = 0; i < sizeof(EXEC_SETUP) / sizeof(EXEC_SETUP[0]); i++) db_result_free(db_execute(EXEC_SETUP[i]));
}
static void engine_ready(void) {
    if (g_exec_ready) return;
    if (system("rm -rf fuzz-db && mkdir -p fuzz-db") != 0 || !db_init("fuzz-db")) { printf("cannot init the fuzz database\n"); exit(1); }
    db_set_synchronous("OFF");
    exec_setup();
    g_exec_ready = 1;
}
static void run_exec(void) {
    engine_ready();
    if (++g_exec_count % 500 == 0) {                         // le tabelle eliminate tornano; niente transazioni appese
        db_result_free(db_execute("ROLLBACK"));
        exec_setup();
    }
    g_buf[g_n] = 0;
    db_result_free(db_execute((const char*)g_buf));
}

// ── HTTP: il server vero nel processo (API, file statici, .htaccess); ogni input è una connessione ──
static const char* const HTTP_SEEDS[] = {
    "GET /index.html HTTP/1.1\r\nHost: localhost\r\nRange: bytes=0-3,5-\r\nIf-None-Match: \"x\"\r\nAccept-Encoding: gzip\r\n\r\n",
    "POST /api/v1/query HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n"
    "1a\r\n{\"sql\":\"SELECT 1 AS x\",\r\n9\r\n\"rows\":1}\r\n0\r\nX-T: 1\r\n\r\n",
    "POST /api/v1/query?database=f&rows=objects&max_rows=1 HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 22\r\n\r\nSELECT * FROM t; SELECT",
    "GET /old/page?a=1&b=%2F%00 HTTP/1.0\r\nHost: blog.localhost:80\r\nCookie: a=b; c\r\nAuthorization: Basic Zm9vOmJhcg==\r\n\r\n",
    "OPTIONS /api/v1/sessions HTTP/1.1\r\nHost: localhost\r\nOrigin: http://x\r\nAccess-Control-Request-Method: POST\r\n\r\n"
    "GET /api/v1/metrics HTTP/1.1\r\nHost: localhost\r\n\r\nGET /dir/ HTTP/1.1\r\n\r\n",
    "GET /../../etc/passwd%00.html HTTP/1.1\r\nHost: [::1]\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n",
};
static const char* const HTTP_WORDS[] = { "\r\n", "\r\n\r\n", ": ", "%", "%00", "%2e%2e/", "/../", "Content-Length: ",
    "Transfer-Encoding: chunked", "Host: ", "HTTP/1.1", "HTTP/1.0", "GET ", "POST ", "0\r\n\r\n", "ffffffff\r\n", ";ext=1",
    "Range: bytes=", "-", ",", "?", "&", "=", "#", " ", "\t", "\x80", "\xff", "Expect: 100-continue", "Connection: keep-alive" };

static SvServer* g_http;
static int g_http_port;
static void* http_thread(void* a) { sv_server_run(a); return NULL; }
static void fz_put(const char* path, const char* text) { FILE* f = fopen(path, "w"); if (f) { fputs(text, f); fclose(f); } }

static void engine_ready(void);
static void http_setup(void) {
    engine_ready();
    if (system("rm -rf fuzz-www && mkdir -p fuzz-www/dir fuzz-www/old") != 0) exit(1);
    fz_put("fuzz-www/index.html", "<p>hello</p>\n");
    fz_put("fuzz-www/dir/a.txt", "abcdefghij");
    fz_put("fuzz-www/.htaccess", "RewriteEngine On\nRewriteCond %{REQUEST_FILENAME} !-f\nRewriteRule ^old/(.*)$ /index.html?p=$1 [QSA,L]\n"
                                 "<FilesMatch \"\\.(log|bak)$\">\nRequire all denied\n</FilesMatch>\nOptions -Indexes\n");
    static SvServerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 0; cfg.quiet = true; cfg.static_dir = "fuzz-www"; cfg.default_db = "f"; cfg.timeout_ms = 2000; cfg.max_body = 1 << 20;
    cfg.mysql = true;                                   // anche il protocollo MySQL, per mycmd (porta libera)
    char err[256];
    g_http = sv_server_start(&cfg, err, sizeof(err));
    if (!g_http) { printf("http server: %s\n", err); exit(1); }
    g_http_port = sv_server_port(g_http);
    pthread_t th;
    pthread_create(&th, NULL, http_thread, g_http);
    pthread_detach(th);
}

static void run_http(void) {
    if (!g_http) http_setup();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)g_http_port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return; }
    (void)!send(fd, g_buf, g_n, MSG_NOSIGNAL);
    shutdown(fd, SHUT_WR);                        // fine dell'input: il server non aspetta altri byte
    char tmp[16384];
    while (recv(fd, tmp, sizeof(tmp), 0) > 0) {}
    close(fd);
}

// ── MySQL: una sessione già entrata (modalità aperta) riceve comandi mutati. L'input è una serie di
// [lunghezza 2 byte LE][comando]: l'imbustatura col numero di sequenza la fa il client, così le mutazioni
// restano comandi (COM_QUERY, COM_STMT_*, COM_BINLOG_DUMP, …) e non pacchetti scartati per la lunghezza ──
static uint8_t g_my_seed[2048];
static size_t g_my_seed_n;
static void my_seed_cmd(const void* p, size_t n) {
    if (g_my_seed_n + 2 + n > sizeof(g_my_seed)) return;
    g_my_seed[g_my_seed_n++] = (uint8_t)n; g_my_seed[g_my_seed_n++] = (uint8_t)(n >> 8);
    memcpy(g_my_seed + g_my_seed_n, p, n); g_my_seed_n += n;
}
static void my_seed_str(uint8_t cmd, const char* text) {
    uint8_t b[256];
    size_t n = strlen(text) + 1 < sizeof(b) ? strlen(text) : sizeof(b) - 2;
    b[0] = cmd; memcpy(b + 1, text, n);
    my_seed_cmd(b, n + 1);
}
static void mycmd_seed(void) {
    my_seed_str(MW_COM_QUERY, "SELECT * FROM t WHERE a > 5; SELECT COUNT(*) FROM u");
    my_seed_str(MW_COM_STMT_PREPARE, "SELECT id, b, c, d FROM t WHERE a = ? AND b <> ?");              // id 1
    static const uint8_t ex1[] = { MW_COM_STMT_EXECUTE, 1,0,0,0, 0, 1,0,0,0, 0x00, 1, 8,0, 0xfd,0,
                                   10,0,0,0,0,0,0,0, 1,'x' };                                          // LONGLONG, VAR_STRING
    my_seed_cmd(ex1, sizeof ex1);
    static const uint8_t ex2[] = { MW_COM_STMT_EXECUTE, 1,0,0,0, 1, 1,0,0,0, 0x02, 0,
                                   20,0,0,0,0,0,0,0 };                                                 // cursore, b NULL
    my_seed_cmd(ex2, sizeof ex2);
    static const uint8_t fe[] = { MW_COM_STMT_FETCH, 1,0,0,0, 2,0,0,0 };
    my_seed_cmd(fe, sizeof fe);
    static const uint8_t rs[] = { MW_COM_STMT_RESET, 1,0,0,0 }, cl[] = { MW_COM_STMT_CLOSE, 1,0,0,0 };
    my_seed_cmd(rs, sizeof rs); my_seed_cmd(cl, sizeof cl);
    my_seed_str(MW_COM_STMT_PREPARE, "INSERT INTO u (t_id, x) VALUES (?, ?)");                         // id 2
    static const uint8_t ld[] = { MW_COM_STMT_SEND_LONG_DATA, 2,0,0,0, 1,0, 'l','o','n','g' };
    my_seed_cmd(ld, sizeof ld);
    static const uint8_t ex3[] = { MW_COM_STMT_EXECUTE, 2,0,0,0, 0, 1,0,0,0, 0x00, 1, 1,0, 0xfc,0, 2 };  // TINY, BLOB dai dati lunghi
    my_seed_cmd(ex3, sizeof ex3);
    my_seed_str(MW_COM_INIT_DB, "f");
    my_seed_str(MW_COM_FIELD_LIST, "t");
    static const uint8_t misc[][3] = { { MW_COM_PING }, { MW_COM_STATISTICS }, { MW_COM_SET_OPTION, 1, 0 }, { MW_COM_RESET_CONNECTION } };
    for (size_t i = 0; i < 4; i++) my_seed_cmd(misc[i], i == 2 ? 3 : 1);
    uint8_t dump[32] = { MW_COM_BINLOG_DUMP, 4,0,0,0, 1,0, 2,0,0,0 };
    memcpy(dump + 11, "binlog.000001", 13);
    my_seed_cmd(dump, 24);
    my_seed_str(MW_COM_QUERY, "SHOW BINLOG EVENTS LIMIT 3");
}
static bool my_recv_pkt(int fd, uint8_t* b, size_t cap, size_t* n) {
    uint8_t h[4];
    if (recv(fd, h, 4, MSG_WAITALL) != 4) return false;
    size_t len = h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
    if (len > cap) return false;
    *n = len;
    return len == 0 || recv(fd, b, len, MSG_WAITALL) == (ssize_t)len;
}
static void run_mycmd(void) {
    if (!g_http) {
        http_setup();
        db_result_free(db_execute("SET GLOBAL log_bin = ON"));     // un binlog da mandare a COM_BINLOG_DUMP
        db_result_free(db_execute("INSERT IGNORE INTO t VALUES (9, 9, 'nine', 9, NULL, NULL)"));
        db_result_free(db_execute("SET GLOBAL log_bin = OFF"));
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)sv_server_mysql_port(g_http)) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    static uint8_t b[1 << 17];
    size_t n;
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || !my_recv_pkt(fd, b, sizeof b, &n)) { close(fd); return; }
    uint32_t caps = MW_CLIENT_PROTOCOL_41 | MW_CLIENT_SECURE_CONNECTION | MW_CLIENT_PLUGIN_AUTH | MW_CLIENT_CONNECT_WITH_DB |
                    MW_CLIENT_LOCAL_FILES | MW_CLIENT_MULTI_STATEMENTS | MW_CLIENT_MULTI_RESULTS | MW_CLIENT_TRANSACTIONS;
    uint8_t lg[96] = { 0, 0, 0, 1 };                         // header: lunghezza dopo, sequenza 1
    size_t ln = 4;
    memcpy(lg + ln, &caps, 4); ln += 4;
    lg[ln + 4] = 255; ln += 28;                               // max packet 0, charset utf8mb4, 23 byte a zero
    memcpy(lg + ln, "root", 5); ln += 5;
    lg[ln++] = 0;                                             // nessuna password
    memcpy(lg + ln, "f", 2); ln += 2;
    memcpy(lg + ln, "mysql_native_password", 22); ln += 22;
    lg[0] = (uint8_t)(ln - 4);
    if (send(fd, lg, ln, MSG_NOSIGNAL) != (ssize_t)ln || !my_recv_pkt(fd, b, sizeof b, &n) || !n || b[0] != 0) { close(fd); return; }
    size_t bn = 0;
    for (size_t i = 0; i + 2 <= g_n;) {
        size_t len = g_buf[i] | (size_t)g_buf[i + 1] << 8;
        i += 2;
        if (len > g_n - i) len = g_n - i;
        if (bn + 4 + len > sizeof b) break;
        b[bn] = (uint8_t)len; b[bn + 1] = (uint8_t)(len >> 8); b[bn + 2] = 0; b[bn + 3] = 0;
        memcpy(b + bn + 4, g_buf + i, len);
        if (len > 5 && b[bn + 4] == MW_COM_BINLOG_DUMP) b[bn + 9] |= 1;   // NON_BLOCK: un dump in attesa fermerebbe il giro
        bn += 4 + len;
        i += len;
    }
    (void)!send(fd, b, bn, MSG_NOSIGNAL);
    shutdown(fd, SHUT_WR);
    while (recv(fd, b, sizeof b, 0) > 0) {}
    close(fd);
}

// ── HTTP/2: frame e HPACK dal client, senza TLS (H2Io su una socketpair); gli stream vanno al server HTTP ──
static int h2_recv(void* ssl, char* buf, int n) {
    int fd = (int)(intptr_t)ssl;
    ssize_t g = recv(fd, buf, (size_t)n, MSG_DONTWAIT);
    if (g > 0) return (int)g;
    if (g < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return -1;
}
static bool h2_send(void* ssl, tls_sock fd, const char* p, size_t n) { (void)ssl; (void)fd; (void)p; (void)n; return true; }
static int  h2_pending(void* ssl) { (void)ssl; return 0; }
static uint8_t g_h2_seed[512];
static size_t g_h2_seed_n;
static void h2_seed(void) {
    uint8_t* p = g_h2_seed;
    size_t k = 0;
    memcpy(p, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24); k = 24;
    uint8_t settings[] = { 0, 0, 6, 0x4, 0, 0, 0, 0, 0, 0, 0x3, 0, 0, 0, 100 };          // SETTINGS max streams
    memcpy(p + k, settings, sizeof(settings)); k += sizeof(settings);
    // HEADERS stream 1, END_STREAM | END_HEADERS: :method GET, :scheme https, :path /, :authority localhost
    uint8_t hb[] = { 0x82, 0x87, 0x84, 0x41, 0x09, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0x40, 0x03, 'x', '-', 'a', 0x01, 'b' };
    uint8_t fh[9] = { 0, 0, (uint8_t)sizeof(hb), 0x1, 0x5, 0, 0, 0, 1 };
    memcpy(p + k, fh, 9); k += 9;
    memcpy(p + k, hb, sizeof(hb)); k += sizeof(hb);
    uint8_t ping[] = { 0, 0, 8, 0x6, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    memcpy(p + k, ping, sizeof(ping)); k += sizeof(ping);
    uint8_t wu[] = { 0, 0, 4, 0x8, 0, 0, 0, 0, 1, 0, 0, 0x10, 0 };                      // WINDOW_UPDATE stream 1
    memcpy(p + k, wu, sizeof(wu)); k += sizeof(wu);
    g_h2_seed_n = k;
}
static void run_h2(void) {
    if (!g_http) http_setup();
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) return;
    (void)!write(sp[0], g_buf, g_n);
    shutdown(sp[0], SHUT_WR);
    H2Io io = { (void*)(intptr_t)sp[1], sp[1], h2_recv, h2_send, h2_pending };
    atomic_int stop = 0;
    h2_serve(&io, g_http_port, "", &stop);
    close(sp[0]);
    close(sp[1]);
}

// ── FastCGI: un php-fpm finto risponde con l'input del fuzzer (record STDOUT/STDERR/END_REQUEST) a una
//    richiesta .php vera; copre fcgi_talk, lo streaming della risposta e la lettura degli header CGI ──
static SvServer* g_php;
static int g_php_port, g_fpm_fd = -1;
static atomic_long g_fpm_hits;  // 0 a fine giro = il server non ha mai parlato col backend: setup rotto, non "nessun errore"
static uint8_t g_fcgi_seed[512];
static size_t g_fcgi_seed_n;
static size_t fcgi_rec(uint8_t* p, int type, const char* data, size_t len, int pad) {
    uint8_t h[8] = { 1, (uint8_t)type, 0, 1, (uint8_t)(len >> 8), (uint8_t)len, (uint8_t)pad, 0 };
    memcpy(p, h, 8);
    memcpy(p + 8, data, len);
    memset(p + 8 + len, 0, (size_t)pad);
    return 8 + len + (size_t)pad;
}
static void fcgi_seed(void) {
    static const char hdr[] = "Status: 404 Not Found\r\nContent-Type: text/html\r\nX-A: b\r\n\r\n<p>x</p>";
    static const char end[8] = { 0 };
    size_t k = 0;
    k += fcgi_rec(g_fcgi_seed + k, 6, hdr, 30, 2);              // header spezzati su due record
    k += fcgi_rec(g_fcgi_seed + k, 7, "PHP Warning: x\n", 15, 0);
    k += fcgi_rec(g_fcgi_seed + k, 6, hdr + 30, sizeof(hdr) - 31, 5);
    k += fcgi_rec(g_fcgi_seed + k, 6, "", 0, 0);
    k += fcgi_rec(g_fcgi_seed + k, 3, end, 8, 0);
    g_fcgi_seed_n = k;
}
static void* fpm_thread(void* a) {
    (void)a;
    for (;;) {
        int c = accept(g_fpm_fd, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; return NULL; }
        atomic_fetch_add(&g_fpm_hits, 1);
        (void)!send(c, g_buf, g_n, MSG_NOSIGNAL);               // il client resta fermo finché la risposta non torna
        shutdown(c, SHUT_WR);
        char tmp[4096];
        while (recv(c, tmp, sizeof(tmp), 0) > 0) {}
        close(c);
    }
}
static const char* const FCGI_WORDS[] = { "\r\n", "\r\n\r\n", "Status: ", "Status: 302", "Location: /", "Location: http://x/",
    "Content-Type: ", "Content-Length: 0", "Set-Cookie: a=b", "X-Powered-By: PHP", ":", "\n" };
static void fcgi_setup(void) {
    engine_ready();
    if (system("rm -rf fuzz-php fuzz-fcgi.sock && mkdir -p fuzz-php") != 0) exit(1);
    fz_put("fuzz-php/x.php", "<?php echo 1;\n");
    g_fpm_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un u = { .sun_family = AF_UNIX };
    snprintf(u.sun_path, sizeof(u.sun_path), "fuzz-fcgi.sock");
    if (g_fpm_fd < 0 || bind(g_fpm_fd, (struct sockaddr*)&u, sizeof(u)) != 0 || listen(g_fpm_fd, 16) != 0) { perror("fpm"); exit(1); }
    pthread_t th;
    pthread_create(&th, NULL, fpm_thread, NULL);
    pthread_detach(th);
    static SvServerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 0; cfg.quiet = true; cfg.static_dir = "fuzz-php"; cfg.default_db = "f"; cfg.timeout_ms = 2000; cfg.max_body = 1 << 20;
    cfg.php_fcgi = "unix:fuzz-fcgi.sock";
    char err[256];
    g_php = sv_server_start(&cfg, err, sizeof(err));
    if (!g_php) { printf("php server: %s\n", err); exit(1); }
    g_php_port = sv_server_port(g_php);
    pthread_create(&th, NULL, http_thread, g_php);
    pthread_detach(th);
}
static void run_fcgi(void) {
    if (!g_php) fcgi_setup();
    static const char* const RQ[] = { "GET /x.php?a=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                                      "HEAD /x.php HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                                      "POST /x.php/info HTTP/1.0\r\nContent-Length: 3\r\n\r\nabc" };
    const char* rq = RQ[rn(3)];
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)g_php_port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return; }
    (void)!send(fd, rq, strlen(rq), MSG_NOSIGNAL);
    char tmp[16384];
    while (recv(fd, tmp, sizeof(tmp), 0) > 0) {}
    close(fd);
}

// ── SMTP e MIME: una sessione intera, poi le pagine del messaggio come le chiede il pannello ──
static MailStore* g_mail;
static const char* const SMTP_SEEDS[] = {
    "EHLO x\r\nMAIL FROM:<a@b.c>\r\nRCPT TO:<d@e.f>\r\nDATA\r\nSubject: =?UTF-8?B?w6g=?=\r\nMIME-Version: 1.0\r\n"
    "Content-Type: multipart/alternative; boundary=\"zz\"\r\n\r\n--zz\r\nContent-Type: text/plain; charset=utf-8\r\n"
    "Content-Transfer-Encoding: quoted-printable\r\n\r\nci=C3=A0o\r\n--zz\r\nContent-Type: text/html\r\n"
    "Content-Transfer-Encoding: base64\r\n\r\nPGI+aGk8L2I+\r\n--zz\r\nContent-Type: image/png; name=a.png\r\n"
    "Content-Disposition: attachment; filename=\"a.png\"\r\nContent-Transfer-Encoding: base64\r\n\r\niVBORw0KGgo=\r\n--zz--\r\n.\r\nQUIT\r\n",
    "HELO y\r\nMAIL FROM:<>\r\nRCPT TO:<x@y>\r\nBDAT 5 LAST\r\nhello\r\nRSET\r\nNOOP\r\nAUTH PLAIN AGZvbwBiYXI=\r\nQUIT\r\n",
};
static void run_smtp(void) {
    if (!g_mail) {
        if (system("rm -rf fuzz-mail && mkdir -p fuzz-mail") != 0) exit(1);
        char err[200];
        g_mail = mail_store_open("fuzz-mail", err, sizeof(err));
        if (!g_mail) { printf("mail store: %s\n", err); exit(1); }
    }
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) return;
    int fl = fcntl(sp[0], F_GETFL, 0);
    fcntl(sp[0], F_SETFL, fl | O_NONBLOCK);
    (void)!write(sp[0], g_buf, g_n);
    shutdown(sp[0], SHUT_WR);
    struct timeval tv = { 1, 0 };
    setsockopt(sp[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    atomic_int stop = 0;
    mail_smtp_serve(g_mail, sp[1], "127.0.0.1", &stop);
    char tmp[4096];
    while (read(sp[0], tmp, sizeof(tmp)) > 0) {}
    close(sp[0]);
    close(sp[1]);
    static const char* const SUB[] = { "/api/messages", "/api/messages/latest", "/api/messages/latest/html", "/api/messages/latest/raw",
                                       "/api/messages/latest/text", "/api/messages/latest/parts/0", "/api/messages/latest/parts/2" };
    for (size_t i = 0; i < sizeof(SUB) / sizeof(SUB[0]); i++) {
        JsonBuf out = {0};
        const char* ct = NULL; const char* xh = NULL;
        mail_web(g_mail, "GET", SUB[i], "q=a&limit=3", &out, &ct, &xh);
        free(out.data);
    }
    if (mail_count(g_mail) > 50) { JsonBuf out = {0}; const char* ct = NULL; const char* xh = NULL; mail_web(g_mail, "DELETE", "/api/messages", "", &out, &ct, &xh); free(out.data); }
}

// ── Redis (RESP2): una connessione intera su un archivio nuovo; il server in un thread, il client legge tutto ──
static const char* const RESP_SEEDS[] = {
    "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n*2\r\n$3\r\nGET\r\n$1\r\nk\r\n*5\r\n$3\r\nSET\r\n$1\r\nt\r\n$1\r\n1\r\n$2\r\nPX\r\n$2\r\n10\r\n"
    "*2\r\n$4\r\nINCR\r\n$1\r\nn\r\n*3\r\n$6\r\nAPPEND\r\n$1\r\nk\r\n$2\r\nzz\r\n*4\r\n$8\r\nGETRANGE\r\n$1\r\nk\r\n$2\r\n-2\r\n$2\r\n-1\r\n",
    "MULTI\r\nLPUSH l a b c\r\nRPUSH l d\r\nLRANGE l 0 -1\r\nEXEC\r\nWATCH l\r\nMULTI\r\nLPOP l\r\nDISCARD\r\nBLPOP l 0.01\r\nBRPOP nope 0.01\r\n",
    "HSET h f 1 g 2\r\nHGETALL h\r\nHINCRBY h f 5\r\nHDEL h g\r\nSADD s a b\r\nSMEMBERS s\r\nSINTER s s\r\nZADD z 1 a 2.5 b -inf c\r\n"
    "ZRANGE z 0 -1 WITHSCORES\r\nZRANGEBYSCORE z (1 +inf\r\nZINCRBY z nan a\r\nSCAN 0 MATCH * COUNT 2\r\nKEYS h*\r\nTYPE z\r\n",
    "SELECT 3\r\nSET a 1 EX 100\r\nTTL a\r\nEXPIRE a -1\r\nSUBSCRIBE c1 c2\r\nPSUBSCRIBE c*\r\nPUBLISH c1 hi\r\nUNSUBSCRIBE\r\nPING\r\n"
    "INFO\r\nDBSIZE\r\nFLUSHDB\r\nEVAL x 0\r\nCLIENT SETNAME a\r\nMSET a 1 b 2\r\nMGET a b c\r\nQUIT\r\n",
};
static const char* const RESP_WORDS[] = { "\r\n", "*", "$", "$-1\r\n", "*-1\r\n", ":", "+", "-", "*2\r\n", "$0\r\n\r\n",
    "9223372036854775807", "-9223372036854775808", "nan", "inf", "-inf", "(", "MULTI\r\n", "EXEC\r\n", "BLPOP", "SUBSCRIBE",
    "ZADD", "HSET", "SETRANGE k 99999 x\r\n", "INCRBYFLOAT", "SCAN", "MATCH", "[", "\\", "*?", "EX", "PX", "KEEPTTL" };
typedef struct { RespStore* r; int fd; atomic_int* stop; } RespArg;
static void* resp_thread(void* p) { RespArg* a = p; resp_serve(a->r, a->fd, a->stop); return NULL; }
static void run_resp(void) {
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) return;
    RespStore* r = resp_store_new(1 << 20);
    atomic_int stop = 0;
    RespArg a = { r, sp[1], &stop };
    pthread_t th;
    if (!r || pthread_create(&th, NULL, resp_thread, &a) != 0) { close(sp[0]); close(sp[1]); resp_store_free(r); return; }
    (void)!send(sp[0], g_buf, g_n, MSG_NOSIGNAL);
    shutdown(sp[0], SHUT_WR);
    char tmp[16384];
    for (;;) {
        struct pollfd pf = { sp[0], POLLIN, 0 };
        int k = poll(&pf, 1, 50);
        if (k == 0) { atomic_store(&stop, 1); continue; }   // fermo su BLPOP o SUBSCRIBE: lo si sveglia
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 || recv(sp[0], tmp, sizeof(tmp), 0) <= 0) break;
    }
    atomic_store(&stop, 1);
    pthread_join(th, NULL);
    close(sp[0]);                                         // sp[1] lo chiude resp_serve
    resp_store_free(r);
}

// ── recupero dal log (WAL): un log vero del motore, mutato, ripassato a wal_recovery su una copia dei file ──
static uint8_t g_wal_seed[1 << 16], *g_wal_db, *g_wal_cat;
static size_t g_wal_seed_n, g_wal_db_n, g_wal_cat_n;
static uint8_t* fz_slurp(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    uint8_t* b = sz > 0 ? malloc((size_t)sz) : NULL;
    *n = b ? fread(b, 1, (size_t)sz, f) : 0;
    fclose(f);
    return b;
}
static FILE* g_wal_quiet;                           // /dev/null per gli avvisi del recupero
static void fz_write(const char* path, const void* p, size_t n) { FILE* f = fopen(path, "wb"); if (f) { fwrite(p, 1, n, f); fclose(f); } }
static void wal_setup(void) {
    engine_ready();
    static const char* const Q[] = {
        "CREATE TABLE fw (a INT PRIMARY KEY, b TEXT, c BLOB)",
        "INSERT INTO fw VALUES (1, 'uno', X'00FF'), (2, 'due', NULL), (3, REPEAT('x', 300), X'01')",
        "CHECKPOINT",                                   // il file del catalogo esiste solo dopo un checkpoint
        "UPDATE fw SET b = REPEAT('y', 900) WHERE a = 2", "DELETE FROM fw WHERE a = 1", "ALTER TABLE fw ADD COLUMN d INT",
        "BEGIN", "INSERT INTO fw VALUES (4, 'q', NULL, 7)", "SAVEPOINT s", "UPDATE fw SET b = REPEAT('z', 2000)", "ROLLBACK TO s",
    };
    for (size_t i = 0; i < sizeof(Q) / sizeof(Q[0]); i++) db_result_free(db_execute(Q[i]));
    // la transazione resta aperta nel log copiato: il recupero deve anche annullarla
    if (system("rm -rf fuzz-wal && mkdir -p fuzz-wal && cp fuzz-db/segvault.db fuzz-db/segvault.cat fuzz-wal/ "
               "&& cp fuzz-db/segvault.wal fuzz-wal/seed.wal") != 0) exit(1);
    db_result_free(db_execute("ROLLBACK"));
    db_result_free(db_execute("DROP TABLE fw"));
    FILE* f = fopen("fuzz-wal/seed.wal", "rb");
    if (f) { g_wal_seed_n = fread(g_wal_seed, 1, sizeof(g_wal_seed), f); fclose(f); }
    g_wal_db = fz_slurp("fuzz-wal/segvault.db", &g_wal_db_n);
    g_wal_cat = fz_slurp("fuzz-wal/segvault.cat", &g_wal_cat_n);
    // il recupero avvisa su stderr a ogni log tagliato: durante il giro lo stderr di stdio va a /dev/null. Solo il
    // FILE* (glibc lo lascia assegnare): i sanitizer scrivono sul descrittore 2, che resta quello vero
    g_wal_quiet = fopen("/dev/null", "w");
    signal(SIGXFSZ, SIG_IGN);                           // oltre il tetto di run_wal la write fallisce, il processo resta
    printf("fuzz wal: seed log %d bytes, data file %d bytes\n", (int)g_wal_seed_n, (int)g_wal_db_n);
    if (!g_wal_db || !g_wal_cat || g_wal_seed_n <= WAL_HDR) { printf("fuzz wal: the seed log is empty (%d bytes)\n", (int)g_wal_seed_n); exit(1); }
}
static void run_wal(void) {
    if (g_n >= WAL_HDR && memcmp(g_buf, "SVWAL2", 6) == 0 && rnd() % 2) {
        // metà dei giri: somme rifatte, così le mutazioni arrivano oltre i controlli del CRC e dell'LSN
        uint32_t c = sv_crc32c(0, g_buf, 32);
        memcpy(g_buf + 32, &c, 4);
        int64_t base, contig;
        memcpy(&base, g_buf + 16, 8);
        memcpy(&contig, g_buf + 24, 8);
        for (size_t pos = WAL_HDR; pos + WAL_REC_HDR <= g_n;) {
            uint32_t len;
            memcpy(&len, g_buf + pos, 4);
            if (len < WAL_REC_HDR || len > g_n - pos) break;
            if ((int64_t)pos >= contig) {   // contig e base vengono dall'input: aritmetica senza segno, niente overflow
                int64_t lsn = (int64_t)((uint64_t)base + ((uint64_t)pos - (uint64_t)contig));
                memcpy(g_buf + pos + 8, &lsn, 8);
            }
            c = sv_crc32c(0, g_buf + pos + 8, len - 8);
            memcpy(g_buf + pos + 4, &c, 4);
            pos += len;
        }
    }
    fz_write("fuzz-wal/x.db", g_wal_db, g_wal_db_n);
    fz_write("fuzz-wal/x.cat", g_wal_cat, g_wal_cat_n);
    fz_write("fuzz-wal/x.wal", g_buf, g_n);
    // un numero di pagina enorme con il CRC giusto estende il file dei dati: tetto a 64 MB, oltre la write fallisce
    struct rlimit old, lim;
    getrlimit(RLIMIT_FSIZE, &old);
    lim = old;
    lim.rlim_cur = 64u << 20;
    setrlimit(RLIMIT_FSIZE, &lim);
    char err[300];
    FILE* real = stderr;
    if (g_wal_quiet) stderr = g_wal_quiet;
    wal_recovery("fuzz-wal/x.wal", "fuzz-wal/x.db", "fuzz-wal/x.cat", err, sizeof(err));
    wal_recovery_trees_free();
    stderr = real;
    setrlimit(RLIMIT_FSIZE, &old);
    remove("fuzz-wal/x.wal");
}

// ── log binario: un file di eventi vero (binlog acceso), mutato e riletto da SHOW BINLOG EVENTS e dal lettore ──
static uint8_t g_bl_seed[1 << 16];
static size_t g_bl_seed_n;
static void binlog_setup(void) {
    engine_ready();
    static const char* const Q[] = {
        "SET GLOBAL log_bin = ON",
        "CREATE TABLE fb (a INT PRIMARY KEY, b VARCHAR(40), c DECIMAL(12,3), d DATETIME(3), e DOUBLE, f BLOB, g TINYINT, h TIME, i YEAR)",
        "INSERT INTO fb VALUES (1, 'uno', 12.5, '2025-01-02 03:04:05.678', 1.5, X'00FF', -3, '12:34:56', 2024), (2, NULL, -0.001, NULL, NULL, NULL, 7, NULL, NULL)",
        "BEGIN", "UPDATE fb SET b = REPEAT('y', 40), c = 999999999.999 WHERE a = 2", "DELETE FROM fb WHERE a = 1", "COMMIT",
        "DROP TABLE fb", "SET GLOBAL log_bin = OFF",
    };
    for (size_t i = 0; i < sizeof(Q) / sizeof(Q[0]); i++) db_result_free(db_execute(Q[i]));
    FILE* f = fopen("fuzz-db/binlog/binlog.000001", "rb");
    if (f) { g_bl_seed_n = fread(g_bl_seed, 1, sizeof(g_bl_seed), f); fclose(f); }
    printf("fuzz binlog: seed file %d bytes\n", (int)g_bl_seed_n);
    if (g_bl_seed_n <= 4 + 19) exit(1);
}
static void run_binlog(void) {
    fz_write("fuzz-db/binlog/binlog.000001", g_buf, g_n);
    char q[96];
    snprintf(q, sizeof q, "SHOW BINLOG EVENTS IN 'binlog.000001' FROM %u", g_n ? (unsigned)(rnd() % g_n) : 4u);
    db_result_free(db_execute(rnd() % 2 ? "SHOW BINLOG EVENTS" : q));
    // come COM_BINLOG_DUMP: ogni evento consegnato, l'FDE con log_pos azzerato e CRC rifatto su una copia
    BlReader* r = bl_reader_open("binlog.000001", 4, rnd() % 2);   // follow: anche il passaggio dopo un ROTATE
    const uint8_t* ev;
    uint32_t len;
    for (int k = 0; r && k < 4096 && bl_reader_next(r, &ev, &len, 0) == 1; k++) {
        static uint8_t cp[1 << 16];
        char info[300];
        bl_event_info(ev, len, info, sizeof info);
        (void)bl_event_name(len > 4 ? ev[4] : 0);
        if (len <= sizeof cp) { memcpy(cp, ev, len); bl_event_zero_logpos(cp, len); }
    }
    bl_reader_close(r);
}

// ── .htaccess: regole mutate su richieste fisse ──
static const char* const HTA_SEEDS[] = {
    "RewriteEngine On\nRewriteBase /app/\nRewriteCond %{HTTP_HOST} ^www\\.(.*)$ [NC]\nRewriteRule ^(.*)$ https://%1/$1 [R=301,L]\n"
    "RewriteCond %{REQUEST_FILENAME} !-f\nRewriteCond %{REQUEST_FILENAME} !-d\nRewriteRule ^(.+)$ index.php?q=$1 [QSA,L,B]\n",
    "<Files \"secret.txt\">\nRequire all denied\n</Files>\nOptions -Indexes +FollowSymLinks\nRewriteEngine on\n"
    "RewriteCond %{QUERY_STRING} (^|&)id=([0-9]+) [OR]\nRewriteCond %{HTTP:X-Forwarded-Proto} =https\nRewriteRule ^p/([a-z]+)/?$ /x/%2/$1 [S=1,C,NE]\n"
    "RewriteRule .* - [F]\nRewriteRule ^gone$ - [G]\n",
};
static void run_htaccess(void) {
    static bool ready;
    if (!ready) { if (system("rm -rf fuzz-hta && mkdir -p fuzz-hta/app/sub") != 0) exit(1); fz_put("fuzz-hta/app/real.txt", "x"); ready = true; }
    FILE* f = fopen("fuzz-hta/app/.htaccess", "wb");
    if (!f) return;
    fwrite(g_buf, 1, g_n, f);
    fclose(f);
    static const char* const PATHS[] = { "/app/real.txt", "/app/p/abc/", "/app/sub/deep/file", "/app/", "/app/gone", "/app/secret.txt" };
    static RwResult out;
    for (size_t i = 0; i < sizeof(PATHS) / sizeof(PATHS[0]); i++) {
        RwRequest rq = { "fuzz-hta", PATHS[i], "id=42&x=%2F", "GET", "www.example.localhost", "X-Forwarded-Proto: https\r\nCookie: a=b\r\n",
                         "127.0.0.1", "GET /app/ HTTP/1.1", 80, i % 2 == 0 };
        rw_apply(&rq, &out);
    }
}

// ── regex e SQL/JSON: pattern / documento mutati contro testi fissi ──
static const char* const RX_SEEDS[] = { "^(a|b)*?c{2,5}[^x-z]\\d+(?:foo|bar)$", "([[:alpha:]]+)@(\\w+\\.)+[a-z]{2,}", "(a*)*b|.{0,3}\\1" };
static void run_regex(void) {
    g_buf[g_n] = 0;
    char err[128];
    SvRegex* re = sv_regex_compile((const char*)g_buf, rnd() & 1, err, sizeof(err));
    if (!re) return;
    static const char* const SUBJ[] = { "aabcc123foo", "x@y.example.com", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!", "", "\xc3\xa8\xe2\x82\xac b" };
    for (size_t i = 0; i < sizeof(SUBJ) / sizeof(SUBJ[0]); i++) {
        size_t st, en, caps[10][2];
        sv_regex_match(re, SUBJ[i]);
        sv_regex_search(re, SUBJ[i], 0, &st, &en);
        sv_regex_search_caps(re, SUBJ[i], 0, caps, 10);
    }
    sv_regex_free(re);
}
// CSV importato dall'app (P3.9): file che arrivano da fuori
static const char* const CSV_SEEDS[] = {
    "id,nome,prezzo\n1,\"Rossi, Mario\",12.5\n2,\"a \"\"b\"\"\",-3\n3,,1e5\n",
    "\xef\xbb\xbf" "col;Città;x\r\n\"multi\nline\";è;+7\r\n",
};
static void run_csv(void) {
    g_buf[g_n] = 0;
    CsvImportInfo info;
    char* sql = csv_to_sql((const char*)g_buf, "imp", true, 0, &info);
    free(sql);
    sql = csv_to_sql((const char*)g_buf, "imp", false, ';', &info);
    free(sql);
    char name[64];
    csv_table_name_from_path((const char*)g_buf, name, sizeof(name));
}
static const char* const SJ_SEEDS[] = {
    "{\"a\": [1, 2.5e3, {\"b\": null, \"c\": \"\\u00e8\\n\"}], \"d\": true, \"e\": {\"f\": [[]]}}",
    "[{\"k\": \"v\"}, -0, 1e-400, \"\\ud83d\\ude00\", false]",
};
static void run_sqljson(void) {
    g_buf[g_n] = 0;
    const char* doc = (const char*)g_buf;
    static const char* const PATHS[] = { "$", "$.a[1]", "$.a[*].b", "$**.c", "$.e.f[0][last]", "$[1 to 3]", "lax $.a" , "$.\"d\"" };
    sj_valid(doc);
    size_t dl = strlen(doc);
    sj_type(doc, dl); sj_length(doc, dl); sj_depth(doc);
    char* k = sj_keys(doc, dl); free(k);
    char* u = sj_unquote(doc, dl); free(u);
    char* q = sj_quote(doc); free(q);
    char* pr = sj_pretty(doc); free(pr);
    char* se = sj_search(doc, true, "%e%"); free(se);
    char* mp = sj_merge_patch(doc, "{\"a\": null, \"z\": [1]}"); free(mp);
    char* mv = sj_merge_preserve(doc, doc); free(mv);
    char* nz = sj_normalize(doc, dl); free(nz);
    sj_contains(doc, dl, "{\"d\": true}", 11);
    for (size_t i = 0; i < sizeof(PATHS) / sizeof(PATHS[0]); i++) {
        const char* st; size_t len;
        sj_extract(doc, PATHS[i], &st, &len);
        for (int op = 0; op < 6; op++) { char* m = sj_modify(doc, PATHS[i], "[1, \"x\"]", op); free(m); }
    }
}

// ── differenziale: SQL casuale (il sottoinsieme comune) su SegVault e su SQLite, stessi risultati ──
static sqlite3* g_lite;
static long g_diff_checked, g_diff_found;
static void gen_expr(char* o, size_t n, int depth) {
    static const char* const COL[] = { "a", "b", "c" };
    int k = depth > 2 ? (int)rn(2) : (int)rn(9);
    char x[600], y[600];
    switch (k) {
        case 0: snprintf(o, n, "%s", COL[rn(3)]); break;
        case 1: snprintf(o, n, "%d", (int)rn(21) - 10); break;
        case 2: gen_expr(x, sizeof(x), depth + 1); gen_expr(y, sizeof(y), depth + 1); snprintf(o, n, "(%s %s %s)", x, (const char*[]){ "+", "-", "*" }[rn(3)], y); break;
        case 3: gen_expr(x, sizeof(x), depth + 1); snprintf(o, n, "ABS(%s)", x); break;
        case 4: gen_expr(x, sizeof(x), depth + 1); gen_expr(y, sizeof(y), depth + 1); snprintf(o, n, "COALESCE(%s, %s)", x, y); break;
        case 5: gen_expr(x, sizeof(x), depth + 1); snprintf(o, n, "CASE WHEN %s > 0 THEN %s ELSE %d END", x, COL[rn(3)], (int)rn(5)); break;
        case 6: gen_expr(x, sizeof(x), depth + 1); snprintf(o, n, "(-%s)", x); break;
        case 7: snprintf(o, n, "NULL"); break;
        default: gen_expr(x, sizeof(x), depth + 1); gen_expr(y, sizeof(y), depth + 1); snprintf(o, n, "NULLIF(%s, %s)", x, y); break;
    }
}
static void gen_cond(char* o, size_t n, int depth) {
    char x[700], y[700];
    int k = depth > 1 ? (int)rn(4) : (int)rn(8);
    switch (k) {
        case 0: case 1: gen_expr(x, sizeof(x), 1); gen_expr(y, sizeof(y), 1);
                snprintf(o, n, "%s %s %s", x, (const char*[]){ "=", "<", ">", "<=", ">=", "<>" }[rn(6)], y); break;
        case 2: gen_expr(x, sizeof(x), 1); snprintf(o, n, "%s IS %sNULL", x, rn(2) ? "NOT " : ""); break;
        case 3: gen_expr(x, sizeof(x), 1); snprintf(o, n, "%s %sBETWEEN %d AND %d", x, rn(2) ? "NOT " : "", (int)rn(10) - 5, (int)rn(10)); break;
        case 4: gen_cond(x, sizeof(x), depth + 1); gen_cond(y, sizeof(y), depth + 1); snprintf(o, n, "(%s) %s (%s)", x, rn(2) ? "AND" : "OR", y); break;
        case 5: gen_cond(x, sizeof(x), depth + 1); snprintf(o, n, "NOT (%s)", x); break;
        case 6: gen_expr(x, sizeof(x), 1); snprintf(o, n, "%s %sIN (%d, %d, NULL, %d)", x, rn(2) ? "NOT " : "", (int)rn(7) - 3, (int)rn(7), (int)rn(3)); break;
        default: snprintf(o, n, "EXISTS (SELECT 1 FROM dt2 WHERE dt2.k = dt.a %s)", rn(2) ? "AND dt2.v > 2" : ""); break;
    }
}
static int lite_cb(void* acc, int nc, char** v, char** c) {
    (void)c;
    char* s = acc;
    size_t l = strlen(s);
    for (int i = 0; i < nc && l < 60000; i++) l += (size_t)snprintf(s + l, 65536 - l, "%s%s", i ? "|" : "", v[i] ? v[i] : "NULL");
    if (l < 65000) { s[l++] = '\n'; s[l] = 0; }
    return 0;
}
static int cmp_lines(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
static void sort_lines(char* s) {                   // multiinsieme di righe: l'ordine non conta
    char* v[4096]; int n = 0;
    for (char* p = strtok(s, "\n"); p && n < 4096; p = strtok(NULL, "\n")) v[n++] = p;
    qsort(v, (size_t)n, sizeof(char*), cmp_lines);
    static char t[65536];
    size_t l = 0;
    for (int i = 0; i < n && l < 65000; i++) l += (size_t)snprintf(t + l, sizeof(t) - l, "%s\n", v[i]);
    t[l] = 0;
    memcpy(s, t, l + 1);
}
static void run_diff(void) {
    if (!g_lite) {
        engine_ready();
        if (sqlite3_open(":memory:", &g_lite) != SQLITE_OK) exit(1);
        const char* setup[] = { "DROP TABLE IF EXISTS dt", "DROP TABLE IF EXISTS dt2",
                                "CREATE TABLE dt (id INT PRIMARY KEY, a INT, b INT, c INT)", "CREATE TABLE dt2 (k INT, v INT)" };
        for (int i = 0; i < 4; i++) { db_result_free(db_execute(setup[i])); sqlite3_exec(g_lite, setup[i], NULL, NULL, NULL); }
        char q[200];
        for (int i = 1; i <= 40; i++) {                 // a: NULL ogni 7 righe, b: NULL ogni 5, c senza NULL
            char av[16], bv[16];
            if (i % 7) snprintf(av, sizeof(av), "%d", i % 9 - 4); else snprintf(av, sizeof(av), "NULL");
            if (i % 5) snprintf(bv, sizeof(bv), "%d", i % 3); else snprintf(bv, sizeof(bv), "NULL");
            snprintf(q, sizeof(q), "INSERT INTO dt VALUES (%d, %s, %s, %d)", i, av, bv, (i * 37) % 11 - 5);
            db_result_free(db_execute(q)); sqlite3_exec(g_lite, q, NULL, NULL, NULL);
            snprintf(q, sizeof(q), "INSERT INTO dt2 VALUES (%d, %d)", i % 6 - 2, i % 4);
            db_result_free(db_execute(q)); sqlite3_exec(g_lite, q, NULL, NULL, NULL);
        }
        // indici secondari: le ricerche per chiave e per intervallo passano dall'indice (stessi risultati di SQLite)
        const char* ix[] = { "CREATE INDEX dt_a ON dt (a)", "CREATE INDEX dt_b ON dt (b)", "CREATE INDEX dt2_k ON dt2 (k)" };
        for (int i = 0; i < 3; i++) { db_result_free(db_execute(ix[i])); sqlite3_exec(g_lite, ix[i], NULL, NULL, NULL); }
    }
    char cond[2000], e1[700], e2[700], sql[4200];
    gen_cond(cond, sizeof(cond), 0);
    gen_expr(e1, sizeof(e1), 1);
    gen_expr(e2, sizeof(e2), 1);
    int form = (int)rn(16);
    // P1.14: join (in pipeline verso gli aggregati o il LIMIT, oppure materializzati): INNER / LEFT / RIGHT / FULL,
    // uguaglianza (hash) o confronto (cicli annidati), tre tabelle
    static const char* jt[] = { "", "LEFT ", "RIGHT ", "FULL " };
    static const char* on[] = { "dt2.k = dt.a", "dt2.k = dt.b AND dt2.v <> dt.c", "dt2.k < dt.a", "dt2.v = dt.b OR dt2.k = dt.c" };
    const char* J = jt[rn(4)];
    const char* O = on[rn(4)];
    if (form == 4) snprintf(sql, sizeof(sql), "SELECT dt.b, COUNT(*), COUNT(dt2.v), SUM(dt2.v), MIN(%s), MAX(dt.c) FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b", e1, J, O, cond);
    else if (form == 5) snprintf(sql, sizeof(sql), "SELECT COUNT(*), SUM(dt2.v), MAX(%s) FROM dt %sJOIN dt2 ON %s WHERE %s", e1, J, O, cond);
    else if (form == 6) snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM (SELECT dt.id, dt2.v FROM dt %sJOIN dt2 ON %s WHERE %s LIMIT %d) q", J, O, cond, (int)rn(60));
    else if (form == 7) snprintf(sql, sizeof(sql), "SELECT x.k, COUNT(*), SUM(y.v), MIN(dt.id) FROM dt %sJOIN dt2 x ON x.k = dt.a %sJOIN dt2 y ON y.v = x.v WHERE %s GROUP BY x.k", J, jt[rn(2)], cond);
    else if (form == 9) snprintf(sql, sizeof(sql), "SELECT dt.b, dt2.k FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b, dt2.k", J, O, cond);   // senza aggregati
    else if (form == 10) snprintf(sql, sizeof(sql), "SELECT b, %s FROM dt WHERE %s GROUP BY b, %s", e1, cond, e1);
    else if (form == 11) snprintf(sql, sizeof(sql), "SELECT DISTINCT dt.b, dt2.k, %s FROM dt %sJOIN dt2 ON %s WHERE %s", e1, J, O, cond);
    else if (form == 12) snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM (SELECT DISTINCT dt.b, dt2.v FROM dt %sJOIN dt2 ON %s WHERE %s LIMIT %d) q", J, O, cond, (int)rn(12));
    else if (form == 13) snprintf(sql, sizeof(sql), "SELECT b, COUNT(DISTINCT %s), SUM(DISTINCT c), COUNT(DISTINCT a, c), LENGTH(GROUP_CONCAT(%s)), LENGTH(GROUP_CONCAT(DISTINCT c)) FROM dt WHERE %s GROUP BY b", e1, e2, cond);
    else if (form == 14) snprintf(sql, sizeof(sql), "SELECT dt.b, COUNT(DISTINCT dt2.v), LENGTH(GROUP_CONCAT(dt2.k)), MIN(DISTINCT %s) FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b", e1, J, O, cond);
    else if (form == 15) snprintf(sql, sizeof(sql), "SELECT dt.b, GROUP_CONCAT(dt2.v ORDER BY %s DESC, dt.id, dt2.k, dt2.v), GROUP_CONCAT(dt.id ORDER BY dt2.v DESC, dt.a, dt.id) FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b", e1, J, O, cond);   // ordine totale: stesso testo di SQLite
    else if (form == 8) snprintf(sql, sizeof(sql), "SELECT dt.id, dt2.k, dt2.v FROM dt %sJOIN dt2 ON %s WHERE %s", J, O, cond);
    else if (form == 0) snprintf(sql, sizeof(sql), "SELECT id, %s, %s FROM dt WHERE %s", e1, e2, cond);
    else if (form == 1) snprintf(sql, sizeof(sql), "SELECT %s, COUNT(*), SUM(%s), MIN(%s), MAX(c) FROM dt WHERE %s GROUP BY %s", "b", e1, e2, cond, "b");
    else if (form == 2) snprintf(sql, sizeof(sql), "SELECT COUNT(*), SUM(CASE WHEN %s THEN 1 ELSE 0 END) FROM dt", cond);
    else {   // indice = valore, ORDER BY intera LIMIT (lettura della sola colonna dell'ordinamento, poi le righe)
        static const char* oc[] = { "id", "c", "a" };
        int o = (int)rn(3);
        bool desc = o == 2 || rn(2);                      // a ammette NULL: solo DESC (i NULL in fondo, come SQLite)
        snprintf(sql, sizeof(sql), "SELECT %s FROM dt WHERE b = %d%s%s%s ORDER BY %s%s LIMIT %d", oc[o], (int)rn(3), rn(2) ? " AND (" : "",
                 "", "", oc[o], desc ? " DESC" : "", 1 + (int)rn(2));
        if (strstr(sql, " AND (")) {                      // con un filtro in più
            char* w = strstr(sql, " AND (") + 6;
            char tail[400];
            snprintf(tail, sizeof(tail), "%s", w);
            snprintf(w, sizeof(sql) - (size_t)(w - sql), "%s)%s", cond, tail);
        }
    }
    static char ra[65536], rb[65536];
    ra[0] = rb[0] = 0;
    if (rn(6) == 0) {
        // P1.14: aggregati durante la lettura / nel pozzo del join contro i gruppi di righe (HAVING con una subquery
        // costringe la strada vecchia): stessi gruppi, stessi valori, anche l'ordine dentro GROUP_CONCAT (con e senza ORDER BY)
        char qa[3000], qb[3100];
        if (rn(2)) snprintf(qa, sizeof(qa), "SELECT b, COUNT(DISTINCT %s), GROUP_CONCAT(%s), GROUP_CONCAT(DISTINCT c SEPARATOR '/'), SUM(DISTINCT a), AVG(c), MAX(%s) FROM dt WHERE %s GROUP BY b", e1, e2, e1, cond);
        else if (rn(2)) snprintf(qa, sizeof(qa), "SELECT b, GROUP_CONCAT(%s ORDER BY a DESC, c), GROUP_CONCAT(DISTINCT b ORDER BY b DESC SEPARATOR ';'), GROUP_CONCAT(c, a ORDER BY %s) FROM dt WHERE %s GROUP BY b", e1, e2, cond);
        else if (rn(2)) snprintf(qa, sizeof(qa), "SELECT dt.b, GROUP_CONCAT(dt2.v ORDER BY dt2.k, %s DESC), GROUP_CONCAT(DISTINCT dt2.k ORDER BY dt2.k DESC SEPARATOR ''), COUNT(*) FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b", e1, J, O, cond);
        else snprintf(qa, sizeof(qa), "SELECT dt.b, COUNT(*), GROUP_CONCAT(dt2.v, '-', dt2.k), COUNT(DISTINCT dt2.k, c), SUM(DISTINCT %s) FROM dt %sJOIN dt2 ON %s WHERE %s GROUP BY dt.b", e1, J, O, cond);
        snprintf(qb, sizeof(qb), "%s HAVING (SELECT 1) = 1", qa);
        QueryResult* r1 = db_execute(qa);
        QueryResult* r2 = db_execute(qb);
        if (r1 && r2 && r1->success && r2->success) {
            g_diff_checked++;
            bool same = r1->num_rows == r2->num_rows && r1->num_cols == r2->num_cols;
            for (int i = 0; same && i < r1->num_rows; i++)
                for (int j = 0; same && j < r1->num_cols; j++) {
                    const Cell* x = &r1->rows[i].cells[j];
                    const Cell* y = &r2->rows[i].cells[j];
                    same = x->is_null == y->is_null && (x->is_null || !strcmp(x->value, y->value));
                }
            if (!same) {
                g_diff_found++;
                if (g_diff_found <= 5) printf("DIFF (aggregati) %s\n", qa);
                FILE* f = fopen("fuzz-diff.txt", "a");
                if (f) { fprintf(f, "-- aggregati\n%s;\n%s;\n", qa, qb); fclose(f); }
            }
        } else if (r1 && r2 && r1->success != r2->success) {       // una sola delle due fallisce: anche questo è diverso
            g_diff_found++;
            if (g_diff_found <= 5) printf("DIFF (aggregati, errore) %s\n", qa);
        }
        db_result_free(r1);
        db_result_free(r2);
        return;
    }
    if (rn(5) == 0) {
        // P1.14: SegVault contro sé stesso. ORDER BY ... LIMIT k OFFSET o su una tabella senza indice per l'ordinamento
        // tiene solo le migliori durante la lettura (TopGate); con un LIMIT enorme no. Le righe o..o+k della seconda devono
        // essere la prima, nello stesso ordine, pareggi compresi (spareggio: l'ordine di lettura)
        static const char* ok2[] = { "c", "b", "a", "c, id", "a DESC", "b DESC, c", "(c * 3) % 7", "CONCAT(b, 'x')" };
        const char* ord = rn(3) ? ok2[rn(8)] : e1;
        int k = 1 + (int)rn(12), o = (int)rn(6);
        char qa[2400], qb[2400];
        if (rn(2)) {
            snprintf(qa, sizeof(qa), "SELECT id, c FROM dt WHERE %s ORDER BY %s LIMIT %d OFFSET %d", cond, ord, k, o);
            snprintf(qb, sizeof(qb), "SELECT id, c FROM dt WHERE %s ORDER BY %s LIMIT 2000000", cond, ord);
        } else {   // anche su un join (pozzo TopSink della pipeline), con le colonne di tutte e due le tabelle
            static const char* jo[] = { "dt2.v", "dt2.k DESC, c", "dt2.v + c", "b, dt2.k", "c" };
            const char* jord = rn(3) ? jo[rn(5)] : ord;
            snprintf(qa, sizeof(qa), "SELECT id, dt2.v FROM dt %sJOIN dt2 ON %s WHERE %s ORDER BY %s LIMIT %d OFFSET %d", J, O, cond, jord, k, o);
            snprintf(qb, sizeof(qb), "SELECT id, dt2.v FROM dt %sJOIN dt2 ON %s WHERE %s ORDER BY %s LIMIT 2000000", J, O, cond, jord);
        }
        QueryResult* r1 = db_execute(qa);
        QueryResult* r2 = db_execute(qb);
        if (r1 && r2 && r1->success && r2->success) {
            g_diff_checked++;
            bool same = r1->num_rows == (r2->num_rows - o > k ? k : r2->num_rows - o > 0 ? r2->num_rows - o : 0);
            for (int i = 0; same && i < r1->num_rows; i++)
                for (int j = 0; same && j < r1->num_cols; j++) {
                    const Cell* x = &r1->rows[i].cells[j];
                    const Cell* y = &r2->rows[i + o].cells[j];
                    same = x->is_null == y->is_null && (x->is_null || !strcmp(x->value, y->value));
                }
            if (!same) {
                g_diff_found++;
                if (g_diff_found <= 5) printf("DIFF (top-N) %s\n", qa);
                FILE* f = fopen("fuzz-diff.txt", "a");
                if (f) { fprintf(f, "-- top-N\n%s;\n%s;\n", qa, qb); fclose(f); }
            }
        }
        db_result_free(r1);
        db_result_free(r2);
        return;
    }
    QueryResult* r = db_execute(sql);
    char* err = NULL;
    int lr = sqlite3_exec(g_lite, sql, lite_cb, rb, &err);
    if (!r || !r->success || lr != SQLITE_OK) {                       // uno dei due rifiuta: non si confronta
        db_result_free(r);
        sqlite3_free(err);
        return;
    }
    size_t l = 0;
    for (int i = 0; i < r->num_rows && l < 60000; i++) {
        for (int j = 0; j < r->num_cols; j++) {
            const Cell* c = &r->rows[i].cells[j];
            l += (size_t)snprintf(ra + l, sizeof(ra) - l, "%s%s", j ? "|" : "", c->is_null ? "NULL" : c->value);
        }
        ra[l++] = '\n'; ra[l] = 0;
    }
    db_result_free(r);
    sort_lines(ra);
    sort_lines(rb);
    g_diff_checked++;
    if (strcmp(ra, rb)) {
        g_diff_found++;
        if (g_diff_found <= 5) printf("DIFF %s\n  segvault: %.300s\n  sqlite:   %.300s\n", sql, ra, rb);
        FILE* f = fopen("fuzz-diff.txt", "a");
        if (f) { fprintf(f, "%s;\n-- segvault:\n%s-- sqlite:\n%s\n", sql, ra, rb); fclose(f); }
    }
}

// ── migrazione da XAMPP/Laragon: lo stesso testo come httpd-vhosts.conf (o sites-enabled/*.conf) e come php.ini ──
static const char* const VH_SEEDS[] = {
    "Define ROOT \"C:/laragon/www\"\nDefine SITE \"app.test\"\n<VirtualHost *:80>\n    DocumentRoot \"${ROOT}/app\"\n    ServerName ${SITE}\n"
    "    ServerAlias *.${SITE}\n</VirtualHost>\n# <VirtualHost *:443>\n<VirtualHost _default_:80>\nDocumentRoot \"C:/xampp/htdocs\"\n"
    "ServerName localhost:80\n</VirtualHost>\n",
    "<VirtualHost *:80>\n DocumentRoot ${US_ROOTF_WWW}/blog\n ServerName blog.test\n</VirtualHost>\n<VirtualHost *:80>\n"
    " DocumentRoot \"/old/disk/htdocs/shop/\"\n ServerName \"shop.test\"\n</VirtualHost>\n<VirtualHost*:80>\n</VirtualHost>\n",
    "memory_limit=128M\nmemory_limit = 512M\nextension=php_mysqli.dll\n;extension=gd\nextension=\"intl\"\nextension = /usr/lib/php/pdo_mysql.so\n"
    "upload_max_filesize = 64M\npost_max_size=\"80M\"\nmax_execution_time=300 ; commento\ndate.timezone=Europe/Rome\n[PHP]\n",
};
static const char* const VH_WORDS[] = { "\n", "<VirtualHost *:80>\n", "</VirtualHost>\n", "DocumentRoot ", "ServerName ", "Define ",
    "${", "}", "${ROOT}", "${US_ROOTF}", "\"", "\\", "/htdocs/", "/www/", "extension=", "=", ";", "#", " ", "\t", ":", "\xff" };
static void run_vhosts(void) {
    static bool ready;
    if (!ready) {
        if (system("rm -rf fuzz-mig && mkdir -p fuzz-mig/x/htdocs/blog fuzz-mig/x/htdocs/shop fuzz-mig/x/htdocs/dashboard fuzz-mig/x/apache/conf/extra "
                   "fuzz-mig/x/php fuzz-mig/lg/www/app fuzz-mig/lg/www/blog fuzz-mig/lg/etc/apache2/sites-enabled fuzz-mig/lg/bin/php/php-8.3.1") != 0) exit(1);
        fz_put("fuzz-mig/x/xampp-control.exe", "");
        ready = true;
    }
    bool lg = rnd() % 2;
    fz_write(lg ? "fuzz-mig/lg/etc/apache2/sites-enabled/auto.app.test.conf" : "fuzz-mig/x/apache/conf/extra/httpd-vhosts.conf", g_buf, g_n);
    fz_write(lg ? "fuzz-mig/lg/bin/php/php-8.3.1/php.ini" : "fuzz-mig/x/php/php.ini", g_buf, g_n);
    MigPlan p;
    char err[300];
    if (migrate_scan(lg ? "fuzz-mig/lg" : "fuzz-mig/x", NULL, NULL, &p, err, sizeof err)) {
        FILE* f = fopen("/dev/null", "w");
        if (f) { migrate_report(&p, f); fclose(f); }
    }
    migrate_free(&p);
}
typedef struct {
    const char* name;
    void (*run)(void);
    size_t maxlen;
    const char* const* seeds;  int nseeds;           // seed di testo, oppure
    const uint8_t* bseed;      size_t bseed_n;        // un seed binario
    const char* const* words;  int nwords;            // parole da inserire (NULL = solo mutazioni di byte)
    bool generated;                                   // l'input lo genera il bersaglio (diff)
} Target;
#define NS(a) (const char* const*)(a), (int)(sizeof(a) / sizeof((a)[0]))

int main(int argc, char** argv) {
    const char* which = argc > 1 ? argv[1] : "all";
    if (__sanitizer_set_death_callback) __sanitizer_set_death_callback(save_crash);
    signal(SIGABRT, on_abort);
    setvbuf(stdout, NULL, _IOLBF, 0);                 // il sanitizer chiude con _exit: le righe già stampate non si perdono
    double secs = argc > 2 ? atof(argv[2]) : 10;
    if (argc > 3) g_rng = strtoull(argv[3], NULL, 10) | 1;
    // schema per decodificare le righe: un po' di tutti i tipi
    g_tsp = schema_new(6);
    snprintf(g_ts.name, sizeof(g_ts.name), "f");
    DataType ty[6] = { SV_TYPE_INT, SV_TYPE_BIGINT, SV_TYPE_VARCHAR, SV_TYPE_FLOAT, SV_TYPE_BOOL, SV_TYPE_TEXT };
    for (int i = 0; i < 6; i++) { g_ts.columns[i].type = ty[i]; snprintf(g_ts.columns[i].name, 64, "c%d", i); g_ts.columns[i].nullable = true; }
    g_ts.num_columns = 6;
    // seed binari: una pagina valida con due righe, un catalogo vero, un login
    static uint8_t page_seed[4096], cat_seed[1 << 16], login_seed[128];
    size_t page_n = 0, cat_n = 0, login_n = 0;
    {
        Page* p = page_create(7);
        Tuple* tu = tuple_create(6);
        tu->values[0].int_val = 5; tu->values[1].bigint_val = 9; tu->values[2].str_val = "abc"; tu->values[3].float_val = 1.5;
        tu->values[4].bool_val = true; tu->values[5].is_null = true;
        size_t rl = 0;
        uint8_t* row = tuple_serialize(tu, &g_ts, &rl);
        page_insert(p, row, (uint16_t)rl);
        page_insert(p, row, (uint16_t)rl);
        memcpy(page_seed, p, 4096);
        page_n = 4096;
        free(row);
        free(tu->values); free(tu);
        page_free(p);
        Catalog* c = catalog_create();
        catalog_add_db(c, "d");
        catalog_add_table(c, "d", &g_ts);
        catalog_save(c, "fuzz-catalog.cat");
        catalog_free(c);
        FILE* f = fopen("fuzz-catalog.cat", "rb");
        if (f) { cat_n = fread(cat_seed, 1, sizeof(cat_seed), f); fclose(f); }
        uint32_t caps = 0x200 | 0x8000 | 0x80000 | 8;
        memcpy(login_seed, &caps, 4);
        login_n = 32;
        memcpy(login_seed + login_n, "root", 5); login_n += 5;
        login_seed[login_n++] = 20; memset(login_seed + login_n, 7, 20); login_n += 20;
        memcpy(login_seed + login_n, "db", 3); login_n += 3;
        memcpy(login_seed + login_n, "mysql_native_password", 22); login_n += 22;
    }
    h2_seed();
    fcgi_seed();
    if (!strcmp(which, "all") || !strcmp(which, "wal")) wal_setup();     // il seed viene dal motore: prima del vettore
    if (!strcmp(which, "all") || !strcmp(which, "binlog")) binlog_setup();
    mycmd_seed();
    Target T[] = {
        { "sql",      run_sql,      8000, NS(SQL_SEEDS),  NULL, 0, NS(SQL_WORDS), false },
        { "json",     run_json,     8000, NS(JSON_SEEDS), NULL, 0, NULL, 0, false },
        { "login",    run_login,    512,  NULL, 0, login_seed, 0, NULL, 0, false },
        { "page",     run_page,     4096, NULL, 0, page_seed, 0, NULL, 0, false },
        { "catalog",  run_catalog,  sizeof(cat_seed), NULL, 0, cat_seed, 0, NULL, 0, false },
        { "exec",     run_exec,     4000, NS(EXEC_SEEDS), NULL, 0, NS(SQL_WORDS), false },
        { "http",     run_http,     16000, NS(HTTP_SEEDS), NULL, 0, NS(HTTP_WORDS), false },
        { "h2",       run_h2,       2048, NULL, 0, g_h2_seed, 0, NULL, 0, false },
        { "smtp",     run_smtp,     8000, NS(SMTP_SEEDS), NULL, 0, NS(HTTP_WORDS), false },
        { "htaccess", run_htaccess, 4000, NS(HTA_SEEDS),  NULL, 0, NS(HTTP_WORDS), false },
        { "regex",    run_regex,    200,  NS(RX_SEEDS),   NULL, 0, NULL, 0, false },
        { "sqljson",  run_sqljson,  4000, NS(SJ_SEEDS),   NULL, 0, NULL, 0, false },
        { "csv",      run_csv,      8000, NS(CSV_SEEDS),  NULL, 0, NULL, 0, false },
        { "resp",     run_resp,     8000, NS(RESP_SEEDS), NULL, 0, NS(RESP_WORDS), false },
        { "fcgi",     run_fcgi,     4096, NULL, 0, g_fcgi_seed, 0, NS(FCGI_WORDS), false },
        { "wal",      run_wal,      sizeof(g_wal_seed), NULL, 0, g_wal_seed, 0, NULL, 0, false },
        { "binlog",   run_binlog,   sizeof(g_bl_seed), NULL, 0, g_bl_seed, 0, NULL, 0, false },
        { "mycmd",    run_mycmd,    8192, NULL, 0, g_my_seed, 0, NS(SQL_WORDS), false },
        { "vhosts",   run_vhosts,   4000, NS(VH_SEEDS),   NULL, 0, NS(VH_WORDS), false },
        { "diff",     run_diff,     0,    NULL, 0, NULL, 0, NULL, 0, true },
    };
    T[2].bseed_n = login_n; T[3].bseed_n = page_n; T[4].bseed_n = cat_n; T[7].bseed_n = g_h2_seed_n; T[14].bseed_n = g_fcgi_seed_n; T[15].bseed_n = g_wal_seed_n; T[16].bseed_n = g_bl_seed_n; T[17].bseed_n = g_my_seed_n;
    int nt = (int)(sizeof(T) / sizeof(T[0]));
    int fails = 0;
    for (int ti = 0; ti < nt; ti++) {
        if (strcmp(which, "all") && strcmp(which, T[ti].name)) continue;
        if (!strcmp(which, "all") && !strcmp(T[ti].name, "diff")) continue;   // il differenziale si chiede da solo
        double t0 = now_s(), per = !strcmp(which, "all") ? secs / (nt - 1) : secs;
        long iters = 0;
        while (now_s() - t0 < per) {
            if (!T[ti].generated) {
                const uint8_t* seed; size_t sn; const uint8_t* other = NULL; size_t on = 0;
                if (T[ti].seeds) {
                    int k = (int)rn((size_t)T[ti].nseeds), o = (int)rn((size_t)T[ti].nseeds);
                    seed = (const uint8_t*)T[ti].seeds[k]; sn = strlen(T[ti].seeds[k]);
                    other = (const uint8_t*)T[ti].seeds[o]; on = strlen(T[ti].seeds[o]);
                } else { seed = T[ti].bseed; sn = T[ti].bseed_n; }
                if (sn > T[ti].maxlen) sn = T[ti].maxlen;
                memcpy(g_buf, seed, sn);
                g_n = sn;
                int rounds = 1 + (int)rn(4);
                for (int r = 0; r < rounds; r++)
                    mutate(g_buf, &g_n, T[ti].maxlen < sizeof(g_buf) - 1 ? T[ti].maxlen : sizeof(g_buf) - 1,
                           T[ti].words, T[ti].nwords, other, on);
            }
            T[ti].run();
            iters++;
            // SV_FUZZ_LEAKCHECK=N: controllo ogni N input; gli ultimi N si tengono e, se c'è una perdita, si ripassano
            // uno per uno per trovare quello che perde
            static long period = -1;
            static uint8_t (*ring)[4096];
            static size_t* rlen;
            if (period < 0) {
                const char* lc = getenv("SV_FUZZ_LEAKCHECK");
                period = lc && __lsan_do_recoverable_leak_check ? atol(lc) : 0;
                if (period > 0) { ring = calloc((size_t)period, 4096); rlen = calloc((size_t)period, sizeof(size_t)); if (!ring || !rlen) period = 0; }
            }
            if (period > 0 && g_n < 4096) {
                long slot = (iters - 1) % period;
                memcpy(ring[slot], g_buf, g_n);
                rlen[slot] = g_n;
                if (slot == period - 1 && __lsan_do_recoverable_leak_check()) {
                    // le perdite restano: non si può ripassare nello stesso processo. La finestra (un input per riga)
                    // si ripassa da fuori, con una bisezione sul numero di input (vedi il commento in testa)
                    FILE* lf = fopen("fuzz-leak.txt", "wb");
                    for (long k = 0; lf && k < period; k++) {
                        for (size_t b = 0; b < rlen[k]; b++) fputc(ring[k][b] == '\n' || ring[k][b] == '\r' ? ' ' : ring[k][b], lf);
                        fputc('\n', lf);
                    }
                    if (lf) fclose(lf);
                    printf("leak in the last %ld inputs: fuzz-leak.txt\n", period);
                    return 1;
                }
            }
        }
        if (T[ti].generated) {
            printf("fuzz %-8s %ld queries in %.0f s: %ld compared with SQLite, %ld different (fuzz-diff.txt)\n",
                   T[ti].name, iters, per, g_diff_checked, g_diff_found);
            if (g_diff_found) fails++;
        } else printf("fuzz %-8s %ld inputs in %.0f s: no sanitizer error\n", T[ti].name, iters, per);
    }
    remove("fuzz-crash.bin");
    remove("fuzz-catalog.cat");
    remove("fuzz-catalog.cat.tmp");
    if (g_http) { sv_server_stop(g_http); usleep(200000); }
    if (g_php) {
        if (!atomic_load(&g_fpm_hits)) { printf("fuzz fcgi: the PHP backend was never reached\n"); fails++; }
        sv_server_stop(g_php); usleep(200000);
    }
    if (g_mail) mail_store_free(g_mail);
    if (g_lite) sqlite3_close(g_lite);
    if (g_exec_ready && !g_http) { db_shutdown(); if (system("rm -rf fuzz-db")) {} }
    if (system("rm -rf fuzz-www fuzz-mail fuzz-hta fuzz-php fuzz-fcgi.sock fuzz-wal")) {}
    return fails ? 1 : 0;
}
