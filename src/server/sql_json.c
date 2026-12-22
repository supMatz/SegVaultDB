/*
SCOPO: SQL e JSON condivisi dal server HTTP (api.c) e dalla libreria in-process (src/bridge/embed.c, EC1):
       parametri '?' e ':nome' sostituiti da letterali, celle e risultati in JSON.
*/
#include "sql_json.h"
#include "../table/binesc.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// ── parametri: '?' sostituiti da letterali SQL ──────────────────
// Si salta ciò che il lexer non legge come codice: stringhe ('...' e "..." con '' e \x),
// identificatori tra backtick, commenti -- e /* */.

static bool append_literal(JsonBuf* o, const JsonVal* v, char* err, size_t errsz, int idx) {
    switch (v->type) {
        case JSON_NULL: jb_lit(o, "NULL"); return true;
        case JSON_BOOL: jb_raw(o, v->boolean ? "TRUE" : "FALSE", v->boolean ? 4 : 5); return true;
        case JSON_NUMBER:
            // tra parentesi: "x-?" con -5 diventerebbe "x--5", cioè un commento
            if (v->num_text[0] == '-') { jb_lit(o, "("); jb_raw(o, v->num_text, strlen(v->num_text)); jb_lit(o, ")"); }
            else jb_raw(o, v->num_text, strlen(v->num_text));
            return true;
        case JSON_STRING:
            jb_lit(o, "'");
            for (size_t i = 0; i < v->len; i++) {            // "\u0000": il byte 0 vero, in forma interna (binesc.h)
                char e2[2] = {0};
                if (v->str[i] == '\'') jb_lit(o, "''");
                else if (v->str[i] == '\\') jb_lit(o, "\\\\");
                else if (v->str[i] == '\0' || (unsigned char)v->str[i] == SV_BIN_ESC) jb_raw(o, e2, sv_bin_put((uint8_t)v->str[i], e2));
                else jb_raw(o, &v->str[i], 1);
            }
            jb_lit(o, "'");
            return true;
        default:
            snprintf(err, errsz, "params[%d]: only null, booleans, numbers and strings can be bound", idx);
            return false;
    }
}

// params: array -> segnaposto '?' nell'ordine; oggetto -> segnaposto con nome ':nome'
char* bind_params(const char* sql, const JsonVal* params, char* err, size_t errsz) {
    JsonBuf o = {0};
    bool named = params && params->type == JSON_OBJECT;
    int used = 0, nparams = params && !named ? params->count : 0;
    size_t n = strlen(sql), i = 0;
    while (i < n) {
        char c = sql[i];
        size_t st = i;
        if (c == '\'' || c == '"' || c == '`') {
            i++;
            while (i < n) {
                if (sql[i] == '\\' && c != '`' && i + 1 < n) { i += 2; continue; }
                if (sql[i] == c) { if (i + 1 < n && sql[i + 1] == c) { i += 2; continue; } i++; break; }
                i++;
            }
            jb_raw(&o, sql + st, i - st);
        } else if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') i++;
            jb_raw(&o, sql + st, i - st);
        } else if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            const char* e = strstr(sql + i + 2, "*/");
            i = e ? (size_t)(e - sql) + 2 : n;
            jb_raw(&o, sql + st, i - st);
        } else if (c == ':' && named && i + 1 < n && (isalpha((unsigned char)sql[i + 1]) || sql[i + 1] == '_') &&
                   (i == 0 || (!isalnum((unsigned char)sql[i - 1]) && sql[i - 1] != '_' && sql[i - 1] != ':'))) {
            size_t a = i + 1, b = a;
            while (b < n && (isalnum((unsigned char)sql[b]) || sql[b] == '_')) b++;
            char name[64];
            if (b - a >= sizeof(name)) { snprintf(err, errsz, "parameter name too long"); free(o.data); return NULL; }
            memcpy(name, sql + a, b - a);
            name[b - a] = '\0';
            const JsonVal* v = json_get(params, name);
            if (!v) { snprintf(err, errsz, "missing parameter :%s", name); free(o.data); return NULL; }
            if (!append_literal(&o, v, err, errsz, used)) { free(o.data); return NULL; }
            used++;
            i = b;
        } else if (c == '?') {
            if (named) { snprintf(err, errsz, "use :name placeholders with named parameters"); free(o.data); return NULL; }
            if (used >= nparams) {
                snprintf(err, errsz, "the SQL has more '?' placeholders than params (%d)", nparams);
                free(o.data);
                return NULL;
            }
            if (!append_literal(&o, &params->items[used], err, errsz, used)) { free(o.data); return NULL; }
            used++;
            i++;
        } else {
            while (i < n && sql[i] != '\'' && sql[i] != '"' && sql[i] != '`' && sql[i] != '-' && sql[i] != '/' && sql[i] != '?' && sql[i] != ':') i++;
            if (i == st) i++;
            jb_raw(&o, sql + st, i - st);
        }
    }
    if (!named && used != nparams) {
        snprintf(err, errsz, "%d params given but the SQL has %d '?' placeholders", nparams, used);
        free(o.data);
        return NULL;
    }
    if (o.oom) { snprintf(err, errsz, "out of memory"); free(o.data); return NULL; }
    if (!o.data) return strdup("");
    return o.data;
}

// ── risultati in JSON ───────────────────────────────────────────

// testo che è già un numero JSON valido (così si scrive senza virgolette)
bool is_json_number(const char* s) {
    const char* p = s;
    if (*p == '-') p++;
    if (*p == '0') p++;
    else if (*p >= '1' && *p <= '9') while (*p >= '0' && *p <= '9') p++;
    else return false;
    if (*p == '.') { p++; if (!isdigit((unsigned char)*p)) return false; while (isdigit((unsigned char)*p)) p++; }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) p++;
    }
    return *p == '\0';
}

// intero oltre 2^53 - 1 (non rappresentabile esattamente in un double di JavaScript)?
static bool beyond_js_int(const char* v) {
    if (*v == '-') v++;
    size_t n = strlen(v);
    for (size_t i = 0; i < n; i++) if (!isdigit((unsigned char)v[i])) return false;
    return n > 16 || (n == 16 && strcmp(v, "9007199254740991") > 0);
}

void cell_json(JsonBuf* b, const Cell* c, bool big_str) {
    if (c->is_null || c->type == CELL_TYPE_NULL) { jb_lit(b, "null"); return; }
    switch (c->type) {
        case CELL_TYPE_INT:
            if (big_str && beyond_js_int(c->value)) { jb_str(b, c->value); return; }
            if (is_json_number(c->value)) { jb_raw(b, c->value, strlen(c->value)); return; }
            break;
        case CELL_TYPE_FLOAT:
            if (is_json_number(c->value)) { jb_raw(b, c->value, strlen(c->value)); return; }
            break;
        case CELL_TYPE_BOOL:
            if (!strcmp(c->value, "1") || !strcasecmp(c->value, "true"))  { jb_lit(b, "true");  return; }
            if (!strcmp(c->value, "0") || !strcasecmp(c->value, "false")) { jb_lit(b, "false"); return; }
            break;
        default: break;
    }
    size_t n = strlen(c->value);
    if (sv_bin_has(c->value, n)) {                         // byte veri: 0x00 diventa \u0000
        char* d = malloc(n);
        if (d) { size_t dl = sv_bin_decode(c->value, n, d); jb_strn(b, d, dl); free(d); return; }
    }
    jb_strn(b, c->value, n);
}

// righe [start, end) di r; se end < num_rows e cursor_id: il resto resta nel cursore cursor_id
void result_page(JsonBuf* b, const QueryResult* r, int start, int end, bool objects, bool big_str, const char* cursor_id) {
    jb_lit(b, "{");
    if (r->num_cols > 0) {
        jb_lit(b, "\"columns\":[");
        for (int j = 0; j < r->num_cols; j++) {
            jb_raw(b, j ? ",{\"name\":" : "{\"name\":", j ? 9 : 8);
            jb_str(b, r->col_names[j]);
            jb_lit(b, ",\"type\":");
            jb_str(b, r->col_types && r->col_types[j] ? r->col_types[j] : "");
            jb_lit(b, "}");
        }
        jb_lit(b, "],\"rows\":[");
        for (int i = start; i < end && !b->oom; i++) {
            const Row* row = &r->rows[i];
            if (i > start) jb_lit(b, ",");
            jb_raw(b, objects ? "{" : "[", 1);
            for (int j = 0; j < row->num_cells && j < r->num_cols; j++) {
                if (j) jb_lit(b, ",");
                if (objects) { jb_str(b, r->col_names[j]); jb_lit(b, ":"); }
                cell_json(b, &row->cells[j], big_str);
            }
            jb_raw(b, objects ? "}" : "]", 1);
        }
        jb_printf(b, "],\"row_count\":%d", end - start);
        if (cursor_id) jb_printf(b, ",\"next\":\"%s\",\"rows_left\":%d", cursor_id, r->num_rows - end);
    } else {
        jb_printf(b, "\"rows_affected\":%lld", r->rows_affected);
        if (r->last_insert_id > 0) jb_printf(b, ",\"last_insert_id\":%lld", r->last_insert_id);
    }
    jb_printf(b, ",\"time_ms\":%.3f}", r->exec_time_ms);
}
