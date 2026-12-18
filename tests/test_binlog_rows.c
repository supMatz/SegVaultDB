// Log binario nel formato di MySQL (P4.4 fase 3): SET GLOBAL log_bin, eventi a righe per transazione,
// ROLLBACK e ROLLBACK TO SAVEPOINT, statement falliti, DDL come QUERY, riavvio e rotazione dei file.
#include "src/bridge/db_api.h"
#include "src/tx/binlog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

#define DIR  "sv_binlog_rows_test"
#define DATA DIR "/data"

static char g_file[32];
static int64_t g_pos;
static void mark(void) { if (!bl_status(g_file, sizeof(g_file), &g_pos)) { g_file[0] = 0; g_pos = 0; } }

// eventi scritti dopo mark(): "Nome" o "Nome:info" per i Query, separati da '|'; i Write_rows di
// (INT, VARCHAR) si decodificano in "Write_rows(id,'nome')" per controllare i byte delle righe
static uint8_t g_last_rows[4096];
static uint32_t g_last_rows_len;
static void trace(char* out, size_t on) {
    out[0] = 0;
    if (!g_file[0]) return;
    BlReader* r = bl_reader_open(g_file, g_pos, true);
    if (!r) { snprintf(out, on, "<no reader>"); return; }
    const uint8_t* ev;
    uint32_t len;
    size_t n = 0;
    bool got = false;
    g_last_rows_len = 0;
    while (bl_reader_next(r, &ev, &len, 0) == 1) {
        char info[300] = "";
        uint8_t type = ev[4];
        if (type == 15 || type == 4) continue;               // FDE e ROTATE di un file nuovo
        if (type == 2) bl_event_info(ev, len, info, sizeof(info));
        if (type == 30 && !got && len <= sizeof(g_last_rows)) { memcpy(g_last_rows, ev, len); g_last_rows_len = len; got = true; }
        n += (size_t)snprintf(out + n, n < on ? on - n : 0, "%s%s%s%s", n ? "|" : "", bl_event_name(type), info[0] ? ":" : "", info);
        if (n >= on) break;
    }
    bl_reader_close(r);
}

// prima riga del primo Write_rows su (id INT, nome VARCHAR(20)): "id,nome" ("" se il formato non torna)
static void first_row(char* out, size_t on) {
    out[0] = 0;
    const uint8_t* b = g_last_rows + 19;
    const uint8_t* e = g_last_rows + g_last_rows_len - 4;
    if (g_last_rows_len < 19 + 10 + 4) return;
    size_t extra = (size_t)(b[8] | b[9] << 8);              // v2: lunghezza dei dati in più (compresi i 2 byte)
    const uint8_t* p = b + 8 + extra;
    if (p + 3 > e || p[0] != 2) return;                     // 2 colonne
    p += 1 + 1;                                             // numero di colonne, bitmap delle presenti
    if (*p++ & 3) return;                                   // NULL bitmap: nessuna delle due è NULL
    if (p + 5 > e) return;
    long id = (long)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
    p += 4;
    size_t sl = *p++;
    if (p + sl > e) return;
    snprintf(out, on, "%ld,%.*s", id, (int)sl, (const char*)p);
}

static int nfiles(void) { BlFile f[64]; return bl_list(f, 64); }

int main(void) {
    char t[4096], row[128];
    test_enter_tmpdir();
    if (system("rm -rf " DIR " && mkdir -p " DATA) != 0) return 1;
    if (!db_init(DATA)) { printf("init failed\n"); return 1; }
    CHECK(ok("CREATE DATABASE shop") && ok("USE shop"), "setup: %s", g_err);
    CHECK(ok("CREATE TABLE p (id INT PRIMARY KEY, nome VARCHAR(20))"), "table: %s", g_err);

    // spento per default: niente cartella, @@log_bin = 0
    struct stat st;
    CHECK(num("SELECT @@log_bin") == 0, "log_bin off by default");
    CHECK(stat(DATA "/binlog/ON", &st) != 0, "no marker while off");
    CHECK(!ok("SET GLOBAL log_bin = maybe") && strstr(g_err, "ON or OFF"), "bad value: %s", g_err);

    CHECK(ok("SET GLOBAL log_bin = ON"), "enable: %s", g_err);
    CHECK(num("SELECT @@log_bin") == 1 && num("SELECT @@global.log_bin") == 1, "log_bin on");
    CHECK(stat(DATA "/binlog/ON", &st) == 0 && stat(DATA "/binlog/binlog.000001", &st) == 0, "marker and first file");
    CHECK(nfiles() == 1, "one file");

    // autocommit: BEGIN, TABLE_MAP, WRITE_ROWS (STMT_END_F), XID
    mark();
    CHECK(ok("INSERT INTO p VALUES (1, 'pane'), (2, 'latte')"), "insert: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:BEGIN|Table_map|Write_rows|Xid"), "autocommit insert: %s", t);
    first_row(row, sizeof(row));
    CHECK(!strcmp(row, "1,pane"), "row image: %s", row);

    // UPDATE e DELETE in autocommit
    mark();
    CHECK(ok("UPDATE p SET nome = 'burro' WHERE id = 2") && ok("DELETE FROM p WHERE id = 1"), "upd/del: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:BEGIN|Table_map|Update_rows|Xid|Query:BEGIN|Table_map|Delete_rows|Xid"), "update and delete: %s", t);

    // ROLLBACK: niente
    mark();
    CHECK(ok("BEGIN") && ok("INSERT INTO p VALUES (10, 'x')") && ok("ROLLBACK"), "rollback: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!t[0], "rolled back tx not logged: %s", t);

    // statement fallito in autocommit: niente
    mark();
    CHECK(!ok("INSERT INTO p VALUES (3, 'a'), (2, 'dup')"), "duplicate fails");
    trace(t, sizeof(t));
    CHECK(!t[0], "failed statement not logged: %s", t);

    // transazione con savepoint: resta solo ciò che sopravvive, in un'unica transazione
    mark();
    CHECK(ok("BEGIN") && ok("INSERT INTO p VALUES (20, 'uno')") && ok("SAVEPOINT a") &&
          ok("INSERT INTO p VALUES (21, 'due')") && ok("ROLLBACK TO SAVEPOINT a") &&
          ok("UPDATE p SET nome = 'tre' WHERE id = 20"), "savepoint tx: %s", g_err);
    CHECK(!ok("INSERT INTO p VALUES (20, 'dup')"), "failed statement inside tx");
    trace(t, sizeof(t));
    CHECK(!t[0], "nothing before COMMIT: %s", t);
    CHECK(ok("COMMIT"), "commit: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:BEGIN|Table_map|Write_rows|Update_rows|Xid"), "savepoint tx: %s", t);
    first_row(row, sizeof(row));
    CHECK(!strcmp(row, "20,uno"), "surviving row: %s", row);
    CHECK(num("SELECT COUNT(*) FROM p") == 2, "rows in table");

    // DDL: un QUERY col database corrente; dentro una transazione conferma prima le righe
    mark();
    CHECK(ok("CREATE TABLE q (a INT)"), "ddl: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:use `shop`; CREATE TABLE q (a INT)"), "ddl query: %s", t);
    mark();
    CHECK(ok("BEGIN") && ok("INSERT INTO q VALUES (7)") && ok("DROP TABLE q"), "implicit commit: %s", g_err);
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:BEGIN|Table_map|Write_rows|Xid|Query:use `shop`; DROP TABLE q"), "rows then ddl: %s", t);
    CHECK(ok("COMMIT"), "commit after ddl");

    // statement su più righe in una sola transazione: un solo ROWS
    mark();
    CHECK(ok("BEGIN") && ok("INSERT INTO p VALUES (30, 'a')") && ok("INSERT INTO p VALUES (31, 'b')") && ok("COMMIT"), "two inserts");
    trace(t, sizeof(t));
    CHECK(!strncmp(t, "Query:BEGIN|Table_map|Write_rows", 32) && strstr(t, "|Xid"), "two inserts in one tx: %s", t);

    // riavvio: resta acceso, file nuovo
    db_shutdown();
    if (!db_init(DATA)) { printf("re-init failed\n"); return 1; }
    CHECK(num("SELECT @@log_bin") == 1, "still on after restart");
    CHECK(nfiles() == 2, "new file after restart: %d", nfiles());
    CHECK(ok("USE shop"), "use");
    mark();
    CHECK(!strcmp(g_file, "binlog.000002"), "current file: %s", g_file);
    CHECK(ok("INSERT INTO p VALUES (40, 'dopo')"), "insert after restart");
    trace(t, sizeof(t));
    CHECK(!strcmp(t, "Query:BEGIN|Table_map|Write_rows|Xid"), "after restart: %s", t);

    // SHOW BINARY LOGS / MASTER STATUS / BINLOG EVENTS
    {
        QueryResult* r = db_execute("SHOW BINARY LOGS");
        CHECK(r && r->success && r->num_rows == 2 && r->num_cols == 3 && !strcmp(r->rows[0].cells[0].value, "binlog.000001") &&
              !strcmp(r->rows[1].cells[0].value, "binlog.000002"), "show binary logs: %s", r && !r->success ? r->error : "rows");
        db_result_free(r);
        r = db_execute("SHOW MASTER STATUS");
        int64_t pos = 0;
        char cur[32];
        bl_status(cur, sizeof(cur), &pos);
        char want[24];
        snprintf(want, sizeof(want), "%lld", (long long)pos);
        CHECK(r && r->success && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "binlog.000002") &&
              !strcmp(r->rows[0].cells[1].value, want), "show master status");
        db_result_free(r);
        r = db_execute("SHOW BINARY LOG STATUS");
        CHECK(r && r->success && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "binlog.000002"), "show binary log status");
        db_result_free(r);
        r = db_execute("SHOW BINLOG EVENTS IN 'binlog.000002'");
        bool good = r && r->success && r->num_cols == 6 && r->num_rows == 5 &&
                    !strcmp(r->rows[0].cells[2].value, "Format_desc") && !strcmp(r->rows[0].cells[1].value, "4") &&
                    !strcmp(r->rows[1].cells[2].value, "Query") && !strcmp(r->rows[1].cells[5].value, "BEGIN") &&
                    !strcmp(r->rows[2].cells[2].value, "Table_map") && !strcmp(r->rows[3].cells[2].value, "Write_rows") &&
                    !strcmp(r->rows[4].cells[2].value, "Xid") && !strcmp(r->rows[4].cells[4].value, want) &&
                    !strcmp(r->rows[1].cells[1].value, r->rows[0].cells[4].value);     // Pos = End_log_pos del precedente
        CHECK(good, "show binlog events: %s", r && !r->success ? r->error : (r && r->num_rows ? r->rows[0].cells[2].value : "no rows"));
        char from[160];
        snprintf(from, sizeof(from), "SHOW BINLOG EVENTS IN 'binlog.000002' FROM %s LIMIT 1, 2", r && r->num_rows > 1 ? r->rows[1].cells[1].value : "4");
        db_result_free(r);
        r = db_execute(from);
        CHECK(r && r->success && r->num_rows == 2 && !strcmp(r->rows[0].cells[2].value, "Table_map") &&
              !strcmp(r->rows[1].cells[2].value, "Write_rows"), "from + limit: %s", r && !r->success ? r->error : "rows");
        db_result_free(r);
        r = db_execute("SHOW BINLOG EVENTS LIMIT 1");
        CHECK(r && r->success && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "binlog.000001"), "default = first file");
        db_result_free(r);
        CHECK(!ok("SHOW BINLOG EVENTS IN 'binlog.000099'") && strstr(g_err, "Could not find"), "missing file: %s", g_err);
        r = db_execute("SHOW RELAYLOG EVENTS");
        CHECK(r && r->success && r->num_rows == 0, "relaylog events empty");
        db_result_free(r);
    }

    // rotazione oltre la soglia; il lettore segue i file
    bl_set_max_size(4096);
    mark();
    for (int i = 0; i < 60; i++) {
        char sql[120];
        snprintf(sql, sizeof(sql), "INSERT INTO p VALUES (%d, 'riga numero %d')", 100 + i, i);
        CHECK(ok(sql), "insert %d: %s", i, g_err);
    }
    CHECK(nfiles() > 2, "rotated: %d files", nfiles());
    trace(t, sizeof(t));
    int xids = 0;
    for (const char* s = t; (s = strstr(s, "Xid")); s += 3) xids++;
    CHECK(xids == 60, "all transactions readable across files: %d", xids);
    bl_set_max_size((int64_t)1 << 30);

    // PURGE BINARY LOGS / RESET MASTER (P4.31)
    {
        BlFile f[64];
        int nf = bl_list(f, 64);
        char q[120];
        CHECK(!ok("PURGE BINARY LOGS TO 'binlog.000099'") && strstr(g_err, "not found"), "purge to missing: %s", g_err);
        CHECK(!ok("PURGE BINARY LOGS TO 'binlog.00000'") && strstr(g_err, "not found"), "purge to bad name: %s", g_err);
        snprintf(q, sizeof(q), "PURGE BINARY LOGS TO './%s'", f[1].name);
        CHECK(ok(q) && nfiles() == nf - 1, "purge to second: %s (%d)", g_err, nfiles());
        bl_list(f, 64);
        CHECK(!strcmp(f[0].name, "binlog.000002") && stat(DATA "/binlog/binlog.000001", &st) != 0, "first file gone: %s", f[0].name);
        CHECK(!ok("PURGE BINARY LOGS TO 'binlog.000001'") && strstr(g_err, "not found"), "purged file no longer in index");
        CHECK(ok("PURGE MASTER LOGS BEFORE '2000-01-01 00:00:00'") && nfiles() == nf - 1, "purge before old date keeps all: %s", g_err);
        CHECK(ok("PURGE BINARY LOGS BEFORE NOW() + INTERVAL 1 DAY") && nfiles() == 1, "purge before future keeps current: %s (%d)", g_err, nfiles());
        CHECK(!ok("PURGE BINARY LOGS BEFORE 'domani'") && strstr(g_err, "DATETIME"), "bad date: %s", g_err);
        CHECK(ok("INSERT INTO p VALUES (60, 'dopo purge')") && nfiles() == 1, "writes go on after purge: %s", g_err);
        CHECK(ok("RESET MASTER") && nfiles() == 1, "reset master: %s", g_err);
        bl_list(f, 64);
        CHECK(!strcmp(f[0].name, "binlog.000001") && f[0].size < 200, "reset restarts at 000001: %s %lld", f[0].name, (long long)f[0].size);
        mark();
        CHECK(ok("INSERT INTO p VALUES (61, 'dopo reset')"), "insert after reset");
        trace(t, sizeof(t));
        CHECK(!strcmp(t, "Query:BEGIN|Table_map|Write_rows|Xid"), "events after reset: %s", t);
    }

    // spento: niente più eventi, il marcatore sparisce
    CHECK(ok("SET GLOBAL log_bin = OFF") && num("SELECT @@log_bin") == 0, "disable: %s", g_err);
    CHECK(stat(DATA "/binlog/ON", &st) != 0, "marker removed");
    BlFile f[64];
    int nf = bl_list(f, 64);
    int64_t sz = nf ? f[nf - 1].size : -1;
    CHECK(ok("INSERT INTO p VALUES (50, 'spento')"), "insert while off");
    nf = bl_list(f, 64);
    CHECK(nf && f[nf - 1].size == sz, "no growth while off");
    {
        QueryResult* r = db_execute("SHOW MASTER STATUS");
        CHECK(r && r->success && r->num_rows == 0 && r->num_cols == 5, "master status empty while off");
        db_result_free(r);
    }
    CHECK(!ok("PURGE BINARY LOGS TO 'binlog.000001'") && strstr(g_err, "not using binary"), "purge while off: %s", g_err);
    CHECK(!ok("RESET MASTER") && strstr(g_err, "not using binary"), "reset while off: %s", g_err);
    db_shutdown();
    if (!db_init(DATA)) { printf("re-init failed\n"); return 1; }
    CHECK(num("SELECT @@log_bin") == 0, "still off after restart");
    db_shutdown();
    return test_summary("binlog rows");
}
