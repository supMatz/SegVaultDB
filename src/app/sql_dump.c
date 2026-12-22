// Dump SQL di un database scritto a blocchi in un file: vedi sql_dump.h (spostato da window.c, CR-M11)
#include "sql_dump.h"
#include "../bridge/db_api.h"
#include "../app/grid_edit.h"     // grid_edit_cell_literal: lo stesso quoting della griglia e degli export
#include "../app/sql_quote.h"
#include "../platform_compat.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { FILE* f; bool err; const char* qt; long long* rows; } DumpOut;
static void dout(DumpOut* o, const char* s) { if (!o->err && fputs(s, o->f) < 0) o->err = true; }
static bool dump_block(void* ud, const QueryResult* r) {
    DumpOut* o = ud;
    char line[600];
    // INSERT estesi come mysqldump: più righe per statement fino a ~1 MB (il reimport è molto più veloce di una
    // INSERT per riga e il file più piccolo); ogni blocco di righe chiude il suo statement
    size_t stmt = 0;
    for (int k = 0; k < r->num_rows && !o->err; k++) {
        if (!stmt) {
            snprintf(line, sizeof(line), "INSERT INTO %s VALUES (", o->qt);
            dout(o, line);
            stmt = strlen(line);
        } else { dout(o, ",("); stmt += 2; }
        for (int c = 0; c < r->rows[k].num_cells; c++) {
            char* lit = grid_edit_cell_literal(&r->rows[k].cells[c]);
            if (c) { dout(o, ", "); stmt += 2; }
            dout(o, lit ? lit : "NULL");
            stmt += lit ? strlen(lit) : 4;
            free(lit);
        }
        dout(o, ")");
        stmt++;
        if (stmt >= (1u << 20) || k == r->num_rows - 1) { dout(o, ";\n"); stmt = 0; }
        (*o->rows)++;
    }
    return !o->err;
}
static bool dump_begin(void* ud, const QueryResult* r) { (void)ud; (void)r; return true; }

// il dump va direttamente nel file, a blocchi: prima (in window.c) tutto il testo stava in memoria e ogni tabella era
// letta con un SELECT * intero (un database da 2 GB voleva più di 4 GB di RAM)
bool sql_dump_database(const char* dbname, const char* path, SqlDumpStats* st, char* err, size_t errn) {
    return sql_dump_database_as(dbname, dbname, path, st, err, errn);
}

bool sql_dump_database_as(const char* dbname, const char* as, const char* path, SqlDumpStats* st, char* err, size_t errn) {
    SqlDumpStats none;
    if (!st) st = &none;
    memset(st, 0, sizeof(*st));
    if (errn) err[0] = '\0';
    char qdb[SQL_IDENT_MAX], qas[SQL_IDENT_MAX];
    // ogni nome tra backtick: il dump si riesegue, un nome come "x; DROP DATABASE y; --" non deve diventare SQL
    if (!sql_ident(qdb, sizeof(qdb), dbname) || !sql_ident(qas, sizeof(qas), as)) { snprintf(err, errn, "the database name has a backtick or a control character"); return false; }
    NameList* nl = db_list_tables(dbname);
    if (!nl) { snprintf(err, errn, "unknown database '%.200s'", dbname); return false; }   // NULL = non esiste
    char tmp[1200], when[32], line[512];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.sv-tmp", path) >= sizeof(tmp)) { db_namelist_free(nl); snprintf(err, errn, "path too long"); return false; }
    errno = 0;
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) { int e = errno; db_namelist_free(nl); snprintf(err, errn, "cannot write %s: %s", path, strerror(e ? e : EIO)); return false; }
    DumpOut o = { f, false, NULL, &st->rows };
    time_t t = time(NULL);
    struct tm* tm = localtime(&t);
    if (!tm || !strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", tm)) snprintf(when, sizeof(when), "-");
    snprintf(line, sizeof(line), "-- SegVault dump of database %s, %s\n\nCREATE DATABASE %s;\nUSE %s;\n\n", qdb, when, qas, qas);
    dout(&o, line);
    bool oom = false;
    for (int i = 0; nl && i < nl->count && !st->failed[0] && !o.err; i++) {
        const char* tn = nl->names[i];
        char qt[SQL_IDENT_MAX];
        if (!sql_ident(qt, sizeof(qt), tn)) { snprintf(st->failed, sizeof(st->failed), "%s", tn); break; }
        char* create = db_get_create_statement_nofk(dbname, tn);   // le FOREIGN KEY alla fine
        if (create) {
            dout(&o, create);
            size_t cl = strlen(create);
            dout(&o, cl && create[cl - 1] == ';' ? "\n" : ";\n");
            db_free_string(create);
        }
        snprintf(line, sizeof(line), "SELECT * FROM %s.%s", qdb, qt);
        o.qt = qt;
        DbRowSink sink = { &o, dump_begin, dump_block };
        QueryResult* r = db_execute_stream(line, &sink);         // a blocchi di righe
        if (!r || !r->success) snprintf(st->failed, sizeof(st->failed), "%s", tn);
        else if (!r->streamed) dump_block(&o, r);                 // (risultato normale: le righe sono qui)
        db_result_free(r);
        dout(&o, "\n");
        st->tables++;
    }
    // chiavi esterne dopo i dati di tutte le tabelle: lo script si ricarica in qualunque ordine
    for (int i = 0; nl && i < nl->count && !o.err; i++) {
        char* fk = db_get_foreign_keys(dbname, nl->names[i]);
        if (fk && fk[0]) dout(&o, fk);
        db_free_string(fk);
    }
    // viste dopo le tabelle; trigger dopo i dati (non devono scattare durante il ripristino); procedure; eventi
    for (int w = 0; w < 4 && !st->failed[0] && !o.err; w++) {
        char* objs = db_get_objects_sql(dbname, w);
        if (!objs) oom = true;
        if (objs && objs[0]) { dout(&o, "\n"); dout(&o, objs); }
        db_free_string(objs);
    }
    db_namelist_free(nl);
    // un dump incompleto scritto come riuscito è peggio di nessun dump: in quel caso il file di prima resta
    if (st->failed[0] || oom || o.err) {
        int e = errno;
        fclose(f);
        remove(tmp);
        if (st->failed[0]) snprintf(err, errn, "cannot read table %.120s", st->failed);
        else if (oom) snprintf(err, errn, "out of memory");
        else snprintf(err, errn, "cannot write %s: %s", path, strerror(e ? e : EIO));
        return false;
    }
    errno = 0;
    if (!sv_fclose_replace(f, tmp, path)) { snprintf(err, errn, "cannot write %s: %s", path, strerror(errno ? errno : EIO)); return false; }
    return true;
}
