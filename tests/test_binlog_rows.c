// Log binario nel formato di MySQL (P4.4 fase 3): SET GLOBAL log_bin, eventi a righe per transazione,
// ROLLBACK e ROLLBACK TO SAVEPOINT, statement falliti, DDL come QUERY, riavvio e rotazione dei file.
#include "src/bridge/db_api.h"
#include "src/tx/binlog.h"
#include "src/tx/binlog_apply.h"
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

// PD1: lato replica, rigiocato sullo stesso motore
static bool rt_exec(void* ud, const char* sql, char* err, size_t errn) {
    QueryResult* r = db_execute(sql);
    bool g = r && r->success;
    if (!g) snprintf(err, errn, "%.300s [%.300s]", r ? r->error : "null", sql);
    db_result_free(r);
    return g;
}
static int rt_cols(void* ud, const char* db, const char* tbl, BaCol* out, int max) { return db_table_cols(db, tbl, out, max); }
static void dump(const char* sql, char* out, size_t on) {
    QueryResult* r = db_execute(sql);
    size_t n = 0;
    out[0] = 0;
    if (!r || !r->success) { snprintf(out, on, "ERR %s", r ? r->error : "null"); db_result_free(r); return; }
    for (int i = 0; i < r->num_rows; i++)
        for (int j = 0; j < r->num_cols; j++)
            n += (size_t)snprintf(out + n, n < on ? on - n : 0, "%s%s", j ? "," : i ? "\n" : "",
                                  r->rows[i].cells[j].is_null ? "NULL" : r->rows[i].cells[j].value);
    db_result_free(r);
}
// eventi da g_file:g_pos alla fine attuale, copiati (il replay ne scrive altri in coda)
#define MAXEV 256
static uint8_t g_evbuf[1 << 17];
static const uint8_t* g_ev[MAXEV];
static uint32_t g_evlen[MAXEV];
static int collect(void) {
    BlReader* r = bl_reader_open(g_file, g_pos, true);
    if (!r) return -1;
    const uint8_t* ev;
    uint32_t len;
    size_t used = 0;
    int n = 0;
    while (n < MAXEV && bl_reader_next(r, &ev, &len, 0) == 1 && used + len <= sizeof(g_evbuf)) {
        memcpy(g_evbuf + used, ev, len);
        g_ev[n] = g_evbuf + used;
        g_evlen[n++] = len;
        used += len;
    }
    bl_reader_close(r);
    return n;
}
// rigioca g_ev[from, to): -1 = tutto bene, altrimenti l'indice dell'evento fallito (err); *bounds = confini
static int replay(BinlogApply* a, int from, int to, int* bounds, char* err, size_t errn) {
    for (int k = from; k < to; k++) {
        int rc = ba_event(a, g_ev[k], g_evlen[k], err, errn);
        if (rc < 0) return k;
        if (bounds) *bounds += rc;
    }
    return -1;
}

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

    // PD1: andata e ritorno. Gli eventi scritti qui, rigiocati da binlog_apply dopo aver tolto le tabelle,
    // le rifanno uguali: DDL come QUERY, righe di molti tipi, chiave composta, tabella senza chiave
    {
        static char before[8192], after[8192], e[700];
        const char* q_rt = "SELECT id,a,b,c,d,e,f,g,HEX(h),i,j,k,l,m,n,o FROM rt ORDER BY id";
        const char* q_np = "SELECT x,y,z FROM np ORDER BY x, y";
        const char* q_cp = "SELECT a,b,v FROM cp ORDER BY a, b";
        mark();
        CHECK(ok("CREATE TABLE rt (id INT PRIMARY KEY, a BIGINT UNSIGNED, b TINYINT, c SMALLINT, d DECIMAL(12,3), e DOUBLE, "
                 "f VARCHAR(30), g TEXT, h BLOB, i DATE, j DATETIME(3), k TIME(2), l TIMESTAMP, m CHAR(4), n BOOLEAN, "
                 "o INT GENERATED ALWAYS AS (id * 2) STORED)"), "rt: %s", g_err);
        CHECK(ok("CREATE INDEX rt_f ON rt ((LOWER(f)))"), "functional index: %s", g_err);
        CHECK(ok("CREATE TABLE np (x INT, y VARCHAR(5), z DOUBLE)"), "np: %s", g_err);
        CHECK(ok("CREATE TABLE cp (a INT, b INT, v TEXT, PRIMARY KEY (a, b))"), "cp: %s", g_err);
        CHECK(ok("INSERT INTO rt (id,a,b,c,d,e,f,g,h,i,j,k,l,m,n) VALUES "
                 "(1, 18446744073709551615, -128, -32768, -123456789.125, 1.5e300, 'ciào', 'riga\\nseconda', x'00C0FF41', "
                 "'2024-02-29', '1999-12-31 23:59:59.123', '-838:59:59.99', '2038-01-19 03:14:07', 'ab', TRUE), "
                 "(2, 0, 127, 32767, 0.001, -2.25, '', '', x'', '0001-01-01', '9999-12-31 00:00:00.000', '00:00:00.5', "
                 "'1970-01-01 00:00:01', 'abcd', FALSE), "
                 "(3, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)"), "rt insert: %s", g_err);
        CHECK(ok("BEGIN") && ok("UPDATE rt SET f = 'Nuovo', d = -0.5, k = '-00:00:01.07' WHERE id = 2")
              && ok("DELETE FROM rt WHERE id = 3") && ok("COMMIT"), "rt tx: %s", g_err);
        CHECK(ok("INSERT INTO np VALUES (1, 'a', 0.5), (1, NULL, 0.25), (2, 'a', NULL)")
              && ok("UPDATE np SET y = 'b' WHERE y IS NULL") && ok("DELETE FROM np WHERE x = 1 AND y = 'a'"), "np dml: %s", g_err);
        CHECK(ok("INSERT INTO cp VALUES (1, 1, 'uno'), (1, 2, 'due'), (2, 1, 'tre')")
              && ok("UPDATE cp SET v = 'DUE' WHERE a = 1 AND b = 2") && ok("DELETE FROM cp WHERE a = 2"), "cp dml: %s", g_err);
        char rt0[sizeof(before) / 4], np0[sizeof(before) / 4], cp0[sizeof(before) / 4];   // tre pezzi e i separatori stanno in before
        dump(q_rt, rt0, sizeof(rt0));
        dump(q_np, np0, sizeof(np0));
        dump(q_cp, cp0, sizeof(cp0));
        snprintf(before, sizeof(before), "%s\n--\n%s\n--\n%s", rt0, np0, cp0);
        char efile[32];
        int64_t epos;
        CHECK(bl_status(efile, sizeof(efile), &epos), "status");
        int nev = collect();
        CHECK(nev > 20 && nev < MAXEV, "events collected: %d", nev);
        CHECK(ok("DROP TABLE rt") && ok("DROP TABLE np") && ok("DROP TABLE cp"), "drop: %s", g_err);

        BinlogApply* a = ba_new(rt_exec, rt_cols, NULL);
        ba_set_pos(a, g_file, (uint64_t)g_pos);
        int bounds = 0, bad = replay(a, 0, nev, &bounds, e, sizeof(e));
        CHECK(bad < 0, "replay: event %d (%s): %s", bad, bad >= 0 ? bl_event_name(g_ev[bad][4]) : "", e);
        CHECK(bounds == 12, "transaction boundaries: %d", bounds);   // 4 DDL e 8 transazioni
        CHECK(!ba_in_tx(a), "not inside a transaction at the end");
        CHECK(!strcmp(ba_file(a), efile) && ba_pos(a) == (uint64_t)epos, "position follows the source: %s:%llu vs %s:%lld",
              ba_file(a), (unsigned long long)ba_pos(a), efile, (long long)epos);
        dump(q_rt, rt0, sizeof(rt0));
        dump(q_np, np0, sizeof(np0));
        dump(q_cp, cp0, sizeof(cp0));
        snprintf(after, sizeof(after), "%s\n--\n%s\n--\n%s", rt0, np0, cp0);
        CHECK(!strcmp(before, after), "same rows after replay:\n%s\n=== got ===\n%s", before, after);
        CHECK(num("SELECT o FROM rt WHERE id = 2") == 4, "generated column recomputed: %s", g_err);

        // di nuovo le sole righe (dopo i 4 DDL): REPLACE e WHERE chiave le rendono idempotenti dove c'è una
        // chiave; np non ne ha e le sue righe tornano due volte, come su MySQL (lo evita la posizione salvata)
        bad = replay(a, 4, nev, NULL, e, sizeof(e));
        CHECK(bad < 0, "second replay: event %d: %s", bad, e);
        dump(q_rt, rt0, sizeof(rt0));
        dump(q_np, np0, sizeof(np0));
        dump(q_cp, cp0, sizeof(cp0));
        CHECK(!strcmp(np0, "1,b,0.25\n1,b,0.25\n2,a,NULL\n2,a,NULL"), "keyless rows come twice: %s", np0);
        snprintf(after, sizeof(after), "%s\n--\n%s\n--\n%s", rt0, "1,b,0.25\n2,a,NULL", cp0);
        CHECK(!strcmp(before, after), "second replay is idempotent on keyed tables:\n%s\n=== got ===\n%s", before, after);
        ba_free(a);

        // errori: righe senza la loro TABLE_MAP, CRC rotto, evento corto o troncato
        int wr = -1;
        for (int k = 0; k < nev && wr < 0; k++) if (g_ev[k][4] == 30) wr = k;
        CHECK(wr >= 0 && g_evlen[wr] < 4096, "a Write_rows event among the collected ones");
        if (wr >= 0 && g_evlen[wr] < 4096) {
            static uint8_t bev[4096];
            uint32_t bl = g_evlen[wr];
            memcpy(bev, g_ev[wr], bl);
            BinlogApply* b = ba_new(rt_exec, rt_cols, NULL);
            CHECK(ba_event(b, bev, bl, e, sizeof(e)) == -1 && strstr(e, "unknown table id"), "rows without table map: %s", e);
            bev[19 + 2] ^= 0x40;
            CHECK(ba_event(b, bev, bl, e, sizeof(e)) == -1 && strstr(e, "checksum"), "corrupted CRC: %s", e);
            CHECK(ba_event(b, bev, 18, e, sizeof(e)) == -1 && strstr(e, "header"), "short event: %s", e);
            CHECK(ba_event(b, bev, bl - 1, e, sizeof(e)) == -1 && strstr(e, "header"), "truncated event: %s", e);
            ba_free(b);
        }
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
