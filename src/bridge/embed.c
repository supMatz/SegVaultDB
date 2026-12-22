/*
SCOPO: libsegvault.so (EC1): il motore in-process con un'API a stringhe JSON, per binding senza codice C
       (ctypes in Python, P/Invoke in .NET, un addon N-API in Node).
       La risposta ha la forma della /query HTTP, così client e documentazione valgono per entrambe.
*/
#include "embed.h"
#include "db_api.h"
#include "common.h"
#include "../server/json.h"
#include "../server/sql_json.h"
#include "../app/sql_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// shortcut: una sola connessione, da un thread alla volta, e niente riapertura dopo svdb_close;
// se servono più connessioni, passare a db_session_new_temp/db_session_enter come fa run_script in api.c.
static int  g_open;
static char g_err[512];

static void set_err(const char* m) { snprintf(g_err, sizeof(g_err), "%s", m ? m : ""); }

const char* svdb_errmsg(void) { return g_err; }
const char* svdb_version(void) { return SV_VERSION_STR; }
void svdb_free(char* p) { free(p); }

int svdb_open(const char* dir) {
    if (g_open) { set_err(g_open == 1 ? "already open" : "the engine was closed and cannot be reopened in this process"); return -1; }
    if (!dir || !*dir) { set_err("no data directory"); return -1; }
    if (!db_init(dir)) { set_err(db_init_error()[0] ? db_init_error() : "cannot open the data directory"); return -1; }
    g_open = 1;
    g_err[0] = '\0';
    return 0;
}

void svdb_close(void) {
    if (g_open == 1) db_shutdown();
    g_open = 2;                                 // il motore non si riapre nello stesso processo
}

static int line_of(const char* s, int pos) {
    int line = 1;
    for (int i = 0; i < pos && s[i]; i++) if (s[i] == '\n') line++;
    return line;
}
// colonna (1-based, in byte) nello script dell'errore di uno statement che comincia a pos: sulla sua prima riga
// la colonna del parser conta dall'inizio dello statement
static int col_of(const char* s, int pos, int err_line, int err_col) {
    if (err_line != 1) return err_col;
    int ls = pos;
    while (ls > 0 && s[ls - 1] != '\n') ls--;
    return err_col + pos - ls;
}

static char* error_json(const char* msg) {
    JsonBuf b = {0};
    jb_lit(&b, "{\"ok\":false,\"results\":[],\"error\":{\"message\":");
    jb_str(&b, msg);
    jb_lit(&b, "}}");
    if (b.oom) { free(b.data); return NULL; }
    return b.data;
}

char* svdb_query(const char* sql, const char* params_json) {
    if (g_open != 1) return error_json("the database is not open (call svdb_open)");
    if (!sql) return error_json("no SQL");
    char perr[256] = "";
    char* script = NULL;
    if (params_json && *params_json) {
        JsonVal* pv = json_parse(params_json, strlen(params_json), perr, sizeof(perr));
        if (!pv) { char m[300]; snprintf(m, sizeof(m), "params: %s", perr); return error_json(m); }
        if (pv->type != JSON_ARRAY && pv->type != JSON_OBJECT) { json_free(pv); return error_json("params must be an array or an object"); }
        script = bind_params(sql, pv, perr, sizeof(perr));
        json_free(pv);
        if (!script) return error_json(perr[0] ? perr : "out of memory");
    } else if (!(script = strdup(sql))) return error_json("out of memory");

    int len = (int)strlen(script), cap = 64, nst;
    SqlRange* ranges = NULL;
    for (;;) {                                  // quanti statement: si raddoppia finché bastano
        free(ranges);
        ranges = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!ranges) { free(script); return error_json("out of memory"); }
        nst = sql_split(script, len, ranges, cap);
        if (nst < cap) break;
        cap *= 2;
    }

    JsonBuf b = {0};
    jb_lit(&b, "{\"ok\":");
    size_t ok_at = b.len;                       // "true " o "false": stessa lunghezza, si corregge alla fine
    jb_lit(&b, "true ,\"results\":[");
    bool failed = false, first = true;
    int idx = 0;
    for (int k = 0; !failed && k < nst; k++) {
        if (!ranges[k].has_code) continue;
        int a = ranges[k].code_start, e = ranges[k].end;
        char saved = script[e];
        script[e] = '\0';
        QueryResult* r = db_execute(script + a);
        script[e] = saved;
        if (!r || !r->success) {
            failed = true;
            int line = r && r->error_line > 0 ? line_of(script, a) + r->error_line - 1 : line_of(script, a);
            jb_lit(&b, "],\"error\":{\"message\":");
            jb_str(&b, r ? r->error : "out of memory");
            jb_printf(&b, ",\"statement\":%d,\"line\":%d,\"column\":%d}", idx, line, r && r->error_line > 0 ? col_of(script, a, r->error_line, r->error_col) : 0);
        } else {
            if (!first) jb_lit(&b, ",");
            first = false;
            result_page(&b, r, 0, r->num_rows, false, true, NULL);
        }
        db_result_free(r);
        idx++;
    }
    if (!failed) jb_lit(&b, "]");
    jb_lit(&b, "}");
    free(ranges);
    free(script);
    if (b.oom) { free(b.data); return error_json("result too large for memory"); }
    if (failed) memcpy(b.data + ok_at, "false", 5);
    return b.data;
}
