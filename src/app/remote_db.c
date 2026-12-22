// AP1: vedi remote_db.h
#include "../server/mysql_client.h"
#include "remote_db.h"
#include "../platform_compat.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// shortcut: al più tante righe per risultato (le altre si scartano); se serve di più, leggere a blocchi come il motore
#define REMOTE_MAX_ROWS 100000

struct RemoteDb {
    Mc m;
    bool up;                       // connessione viva (false dopo un errore di rete o un'interruzione)
    atomic_bool cancel;
    char host[256], user[128], pw[128], db[128];
    int port;
    char label[400];
};

bool remote_parse_url(const char* url, char* user, size_t un, char* pw, size_t pn, char* host, size_t hn, int* port,
                      char* db, size_t dn) {
    while (*url == ' ') url++;
    if (!strncmp(url, "mysql://", 8)) url += 8;
    const char* at = strrchr(url, '@');                // la password può contenere '@': conta l'ultima
    if (!at) return false;
    const char* colon = memchr(url, ':', (size_t)(at - url));
    size_t ul = (size_t)((colon ? colon : at) - url);
    if (!ul || ul >= un) return false;
    snprintf(user, un, "%.*s", (int)ul, url);
    if (colon) {
        size_t pl = (size_t)(at - colon - 1);
        if (pl >= pn) return false;
        snprintf(pw, pn, "%.*s", (int)pl, colon + 1);
    } else pw[0] = '\0';
    const char* h = at + 1, *slash = strchr(h, '/');
    const char* end = slash ? slash : h + strlen(h);
    while (end > h && end[-1] == ' ') end--;
    const char* pc = NULL;
    if (*h == '[') {                                  // [::1]:3307
        const char* rb = memchr(h, ']', (size_t)(end - h));
        if (!rb) return false;
        if ((size_t)(rb - h - 1) >= hn) return false;
        snprintf(host, hn, "%.*s", (int)(rb - h - 1), h + 1);
        if (rb + 1 < end) { if (rb[1] != ':') return false; pc = rb + 1; }
    } else {
        pc = memchr(h, ':', (size_t)(end - h));
        size_t hl = (size_t)((pc ? pc : end) - h);
        if (!hl || hl >= hn) return false;
        snprintf(host, hn, "%.*s", (int)hl, h);
    }
    *port = 3306;
    if (pc) {
        char* e;
        long v = strtol(pc + 1, &e, 10);
        if (e != end || v < 1 || v > 65535) return false;
        *port = (int)v;
    }
    db[0] = '\0';
    if (slash) {
        const char* d = slash + 1;
        size_t dl = strlen(d);
        while (dl && d[dl - 1] == ' ') dl--;
        if (dl >= dn) return false;
        snprintf(db, dn, "%.*s", (int)dl, d);
    }
    return true;
}

// `nome` con i backtick raddoppiati
static void quote_ident(char* out, size_t n, const char* s) {
    size_t k = 0;
    if (n < 3) { if (n) out[0] = '\0'; return; }
    out[k++] = '`';
    for (; *s && k + 3 < n; s++) { if (*s == '`') out[k++] = '`'; out[k++] = *s; }
    out[k++] = '`';
    out[k] = '\0';
}

static bool connect_now(RemoteDb* r, char* err, size_t errn) {
    bool refused;
    r->up = false;
    if (!mc_connect(&r->m, r->host, r->port, 0, &refused)) { snprintf(err, errn, "%s", r->m.err); return false; }
    if (!mc_login(&r->m, r->user, r->pw)) { snprintf(err, errn, "%s", r->m.err); mc_close(&r->m); return false; }
    mc_query(&r->m, "SET NAMES utf8mb4", NULL, NULL);
    if (r->db[0]) {
        char q[300];
        snprintf(q, sizeof(q), "USE ");
        quote_ident(q + 4, sizeof(q) - 4, r->db);
        if (!mc_query(&r->m, q, NULL, NULL)) { snprintf(err, errn, "%s", r->m.err); mc_close(&r->m); return false; }
    }
    r->up = true;
    return true;
}

RemoteDb* remote_open(const char* host, int port, const char* user, const char* pw, const char* db, char* err, size_t errn) {
    RemoteDb* r = calloc(1, sizeof(*r));
    if (!r) { snprintf(err, errn, "out of memory"); return NULL; }
    r->m.fd = MC_NOSOCK;
    snprintf(r->host, sizeof(r->host), "%s", host);
    snprintf(r->user, sizeof(r->user), "%s", user);
    snprintf(r->pw, sizeof(r->pw), "%s", pw ? pw : "");
    snprintf(r->db, sizeof(r->db), "%s", db ? db : "");
    r->port = port;
    if (!connect_now(r, err, errn)) { free(r); return NULL; }
    snprintf(r->label, sizeof(r->label), "%s@%s:%d (%.60s)", user, host, port, r->m.version);
    return r;
}

typedef struct { QueryResult* res; int cap; CellType* ct; bool* bin; bool full; } Acc;

static CellType cell_type(uint8_t t) {
    switch (t) {
        case 1: case 2: case 3: case 8: case 9: case 13: return CELL_TYPE_INT;
        case 0: case 4: case 5: case 246: return CELL_TYPE_FLOAT;
        case 7: case 10: case 11: case 12: case 14: return CELL_TYPE_DATE;
        default: return CELL_TYPE_STRING;
    }
}

static const char* type_name(uint8_t t, bool bin) {
    switch (t) {
        case 0: case 246: return "DECIMAL";
        case 1: return "TINYINT"; case 2: return "SMALLINT"; case 3: return "INT"; case 4: return "FLOAT";
        case 5: return "DOUBLE"; case 7: return "TIMESTAMP"; case 8: return "BIGINT"; case 9: return "MEDIUMINT";
        case 10: case 14: return "DATE"; case 11: return "TIME"; case 12: return "DATETIME"; case 13: return "YEAR";
        case 16: return "BIT"; case 245: return "JSON"; case 247: return "ENUM"; case 248: return "SET";
        case 255: return "GEOMETRY";
        case 249: case 250: case 251: case 252: return bin ? "BLOB" : "TEXT";
        default: return bin ? "VARBINARY" : "VARCHAR";
    }
}

static bool on_head(void* ud, int nc, const McCol* c) {
    Acc* a = ud;
    QueryResult* r = calloc(1, sizeof(*r));
    a->ct = calloc((size_t)nc, sizeof(*a->ct));
    a->bin = calloc((size_t)nc, sizeof(*a->bin));
    if (r) { r->col_names = calloc((size_t)nc, sizeof(char*)); r->col_types = calloc((size_t)nc, sizeof(char*)); }
    if (!r || !a->ct || !a->bin || !r->col_names || !r->col_types) {
        if (r) { free(r->col_names); free(r->col_types); free(r); }
        return false;
    }
    r->num_cols = nc;
    for (int i = 0; i < nc; i++) {
        a->bin[i] = c[i].charset == 63 && c[i].type >= 249 && c[i].type <= 254;   // 63 = binary
        a->ct[i] = a->bin[i] ? CELL_TYPE_BLOB : cell_type(c[i].type);
        r->col_names[i] = strdup(c[i].name);
        r->col_types[i] = strdup(type_name(c[i].type, a->bin[i]));
    }
    r->success = true;
    a->res = r;
    return true;
}

static bool on_row(void* ud, int nc, const McCol* c, const char* const* v, const size_t* l) {
    (void)c;
    Acc* a = ud;
    QueryResult* r = a->res;
    if (!r || nc != r->num_cols) return false;
    if (r->num_rows >= REMOTE_MAX_ROWS) { a->full = true; return true; }
    if (r->num_rows >= a->cap) {
        int ncap = a->cap ? a->cap * 2 : 64;
        Row* rows = realloc(r->rows, sizeof(Row) * (size_t)ncap);
        if (!rows) return false;
        r->rows = rows;
        a->cap = ncap;
    }
    char** tmp = calloc((size_t)nc, sizeof(char*));
    if (!tmp) return false;
    bool ok = true;
    for (int i = 0; i < nc && ok; i++) {
        if (!v[i]) continue;
        if (a->bin[i]) {                                // binari come 0x esadecimale (la griglia vuole testo)
            static const char hx[] = "0123456789ABCDEF";
            tmp[i] = malloc(l[i] * 2 + 3);
            if (!tmp[i]) { ok = false; break; }
            tmp[i][0] = '0'; tmp[i][1] = 'x';
            for (size_t k = 0; k < l[i]; k++) {
                tmp[i][2 + 2 * k] = hx[(uint8_t)v[i][k] >> 4];
                tmp[i][3 + 2 * k] = hx[(uint8_t)v[i][k] & 15];
            }
            tmp[i][2 + 2 * l[i]] = '\0';
        } else {
            tmp[i] = malloc(l[i] + 1);
            if (!tmp[i]) { ok = false; break; }
            memcpy(tmp[i], v[i], l[i]);
            tmp[i][l[i]] = '\0';                        // un NUL dentro un testo lo tronca: la griglia non lo mostrerebbe
        }
    }
    if (ok) ok = db_row_set(&r->rows[r->num_rows], nc, (const char* const*)tmp, a->ct);
    if (ok) r->num_rows++;
    for (int i = 0; i < nc; i++) free(tmp[i]);
    free(tmp);
    return ok;
}

// "USE nome" riuscito: il database da riprendere dopo una riconnessione
static void track_use(RemoteDb* r, const char* sql) {
    while (isspace((unsigned char)*sql)) sql++;
    if (strncasecmp(sql, "use", 3) || !isspace((unsigned char)sql[3])) return;
    sql += 3;
    while (isspace((unsigned char)*sql)) sql++;
    char q = *sql == '`' ? '`' : 0;
    if (q) sql++;
    size_t k = 0;
    for (; *sql && k + 1 < sizeof(r->db); sql++) {
        if (q && *sql == '`') { if (sql[1] == '`') { r->db[k++] = '`'; sql++; continue; } break; }
        if (!q && (isspace((unsigned char)*sql) || *sql == ';')) break;
        r->db[k++] = *sql;
    }
    r->db[k] = '\0';
}

static QueryResult* error_result(const char* msg) {
    QueryResult* r = calloc(1, sizeof(*r));
    if (r) snprintf(r->error, sizeof(r->error), "%s", msg);
    return r;
}

QueryResult* remote_execute(RemoteDb* r, const char* sql) {
    char err[300];
    atomic_store(&r->cancel, false);
    if (!r->up) {
        mc_close(&r->m);
        if (!connect_now(r, err, sizeof(err))) {
            char msg[640];
            snprintf(msg, sizeof(msg), "Cannot reconnect to %s:%d: %s", r->host, r->port, err);
            return error_result(msg);
        }
    }
    Acc a = {0};
    double t0 = sv_get_time_ms();
    bool ok = mc_query_cols(&r->m, sql, on_head, on_row, &a);
    QueryResult* res = a.res;
    if (!ok) {
        bool lost = !strncmp(r->m.err, "connection lost", 15);
        if (lost) r->up = false;
        if (atomic_load(&r->cancel)) snprintf(err, sizeof(err), "Query cancelled");   // stesso testo di db_execute: la finestra lo riconosce
        else snprintf(err, sizeof(err), "%s", r->m.err);
        if (res) db_result_free(res);
        res = error_result(err);
    } else if (!res) {                                  // OK senza righe
        res = calloc(1, sizeof(*res));
        if (res) {
            res->success = true;
            res->rows_affected = (long long)r->m.affected;
            res->last_insert_id = (long long)r->m.insert_id;
        }
        track_use(r, sql);
    } else if (a.full) {
        snprintf(res->error, sizeof(res->error), "Only the first 100000 rows were kept");   // testo fisso: si traduce (= REMOTE_MAX_ROWS)
    }
    free(a.ct); free(a.bin);
    if (res) res->exec_time_ms = sv_get_time_ms() - t0;
    return res;
}

void remote_cancel(RemoteDb* r) {
    if (!r) return;
    atomic_store(&r->cancel, true);
    if (r->up) mc_abort(&r->m);
}

void remote_close(RemoteDb* r) {
    if (!r) return;
    mc_close(&r->m);
    memset(r->pw, 0, sizeof(r->pw));
    free(r);
}

const char* remote_label(const RemoteDb* r) { return r ? r->label : ""; }
