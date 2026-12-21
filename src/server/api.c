/*
SCOPO: API JSON del database: parametri '?', risultati in JSON, POST /api/v1/query con le sessioni, endpoint salvati, catalogo.
       Diviso da server.c (CR-M6); i tipi comuni stanno in server_int.h.
*/
#ifdef _WIN32
  #define _CRT_RAND_S
#endif
#include "server_int.h"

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
                char e2[2];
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
static char* bind_params(const char* sql, const JsonVal* params, char* err, size_t errsz) {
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
static bool is_json_number(const char* s) {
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

static void cell_json(JsonBuf* b, const Cell* c, bool big_str) {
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

// forma dei risultati di /query
typedef struct {
    bool        objects;     // righe come oggetti {"col": v} invece di array
    bool        big_str;     // "big_ints": "string": interi oltre 2^53 come stringhe
    long long   max_rows;    // > 0: al massimo tante righe, il resto in un cursore ("next")
    SvServer*   s;           // per i cursori
    const char* user;
} JsonOpts;

void qcursor_drop(struct QCursor* c) { db_result_free(c->r); memset(c, 0, sizeof(*c)); }

// righe [start, end) di r; se end < num_rows e cursor_id: il resto resta nel cursore cursor_id
static void result_page(JsonBuf* b, const QueryResult* r, int start, int end, bool objects, bool big_str, const char* cursor_id) {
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

// un risultato di /query. true = r è passato a un cursore (chi chiama non lo libera)
static bool result_json(JsonBuf* b, QueryResult* r, const JsonOpts* jo) {
    int end = r->num_rows;
    if (jo->max_rows > 0 && r->num_cols > 0 && (long long)r->num_rows > jo->max_rows && jo->s) end = (int)jo->max_rows;
    if (end == r->num_rows) { result_page(b, r, 0, end, jo->objects, jo->big_str, NULL); return false; }
    SvServer* s = jo->s;
    char id[40];
    if (!sv_random_token(id, 16)) { result_page(b, r, 0, r->num_rows, jo->objects, jo->big_str, NULL); return false; }
    double now = now_ms();
    mx_lock(&s->conn_mx);
    int slot = -1, oldest = 0;
    for (int i = 0; i < QCURSORS; i++) {
        if (s->cursors[i].r && now - s->cursors[i].last > QCURSOR_IDLE_MS) qcursor_drop(&s->cursors[i]);
        if (!s->cursors[i].r && slot < 0) slot = i;
        if (s->cursors[i].last < s->cursors[oldest].last) oldest = i;
    }
    if (slot < 0) { qcursor_drop(&s->cursors[oldest]); slot = oldest; }   // tutti occupati: si perde il più vecchio
    struct QCursor* c = &s->cursors[slot];
    snprintf(c->id, sizeof(c->id), "%s", id);
    snprintf(c->user, sizeof(c->user), "%s", jo->user ? jo->user : "");
    c->r = r;
    c->pos = end;
    c->last = now;
    c->objects = jo->objects;
    c->big_str = jo->big_str;
    mx_unlock(&s->conn_mx);
    // r appartiene al cursore ma nessuno lo tocca finché questa richiesta non finisce: chi lo legge deve
    // conoscere l'id, che il client riceve solo con questa risposta
    result_page(b, r, 0, end, jo->objects, jo->big_str, id);
    return true;
}

// {"cursor": "...", "max_rows": n}: la pagina seguente di un risultato (senza toccare il motore)
static void handle_cursor(SvServer* s, Response* rs, const char* id, long long max_rows, const char* user) {
    double t0 = now_ms();
    mx_lock(&s->conn_mx);
    struct QCursor* c = NULL;
    for (int i = 0; i < QCURSORS && !c; i++)
        if (s->cursors[i].r && secret_equal(s->cursors[i].id, id) && now_ms() - s->cursors[i].last <= QCURSOR_IDLE_MS) c = &s->cursors[i];
    if (!c || strcmp(c->user, user ? user : "")) {
        mx_unlock(&s->conn_mx);
        json_error(rs, 404, "cursor not found or expired (cursors last 5 minutes after their last page)");
        return;
    }
    // la pagina si scrive tenendo il cursore (conn_mx): un'altra richiesta con lo stesso id aspetta
    QueryResult* r = c->r;
    int start = c->pos;
    int end = max_rows > 0 && (long long)(r->num_rows - start) > max_rows ? start + (int)max_rows : r->num_rows;
    JsonBuf* b = &rs->body;
    jb_lit(b, "{\"ok\":true,\"results\":[");
    result_page(b, r, start, end, c->objects, c->big_str, end < r->num_rows ? c->id : NULL);
    rs->rows += end - start;
    if (end < r->num_rows) { c->pos = end; c->last = now_ms(); }
    else qcursor_drop(c);
    mx_unlock(&s->conn_mx);
    jb_printf(b, "],\"time_ms\":%.3f}", now_ms() - t0);
    rs->status = 200;
    if (b->oom) json_error(rs, 500, "result too large for memory");
}

static int line_of(const char* s, int pos) {
    int line = 1;
    for (int i = 0; i < pos && s[i]; i++) if (s[i] == '\n') line++;
    return line;
}

bool in_transaction(void) {
    SessionInfo* si = db_session_info();
    bool r = si && si->in_transaction;
    db_session_free(si);
    return r;
}

// il motore è occupato da questa richiesta: il watchdog (sv_server_run) la può interrompere
void exec_begin(SvServer* s) {
    mx_lock(&s->exec_mx);
    mx_lock(&s->conn_mx);
    s->exec_since = now_ms();
    s->timed_out = false;
    mx_unlock(&s->conn_mx);
}

bool exec_timed_out(SvServer* s) {
    mx_lock(&s->conn_mx);
    bool t = s->timed_out;
    mx_unlock(&s->conn_mx);
    return t;
}

void exec_end(SvServer* s) {
    mx_lock(&s->conn_mx);
    s->exec_since = 0;
    if (s->timed_out) db_clear_cancel();
    s->timed_out = false;
    mx_unlock(&s->conn_mx);
    mx_unlock(&s->exec_mx);
}

// il motore per una funzione interna del server (endpoint salvati): una sessione temporanea, così la
// sessione predefinita (l'editor della GUI, che lavora insieme al server) non cambia database
static DbSession* engine_enter(SvServer* s) {
    mx_lock(&s->exec_mx);
    DbSession* t = db_session_new_temp();
    if (t && !db_session_enter(t)) { db_session_end(t); t = NULL; }
    return t;
}

static void engine_leave(SvServer* s, DbSession* t) {
    if (t) { db_session_leave(t); db_session_end(t); }
    mx_unlock(&s->exec_mx);
}

// un'altra sessione tiene un lock che serve a questa richiesta (vedi db_set_lock_wait_hooks): mentre il
// motore aspetta il rilascio, il turno sul motore passa agli altri, poi si riprende
void lock_wait_leave(void* ud) { exec_end((SvServer*)ud); }
void lock_wait_enter(void* ud) { exec_begin((SvServer*)ud); }

// ── POST /api/v1/query ──────────────────────────────────────────

// ── sessioni ────────────────────────────────────────────────────

// chiude le sessioni inattive e annulla le transazioni ferme (con exec_mx preso)
static void expire_sessions(SvServer* s) {
    double now = now_ms();
    for (int i = 0; i < SV_MAX_SESSIONS; i++) {
        SvSess* x = &s->sess[i];
        if (!x->db) continue;
        double idle = now - x->last_ms;
        if (idle > SESSION_IDLE_MS || (db_session_in_transaction(x->db) && idle > TX_IDLE_MS)) {
            db_session_end(x->db);
            memset(x, 0, sizeof(*x));
        }
    }
}

// (con exec_mx preso dal chiamante oppure no: si prende qui per la ricerca)
static SvSess* find_session(SvServer* s, const char* id) {
    mx_lock(&s->exec_mx);
    SvSess* r = NULL;
    for (int i = 0; i < SV_MAX_SESSIONS && !r; i++)
        if (s->sess[i].db && secret_equal(s->sess[i].id, id)) r = &s->sess[i];
    mx_unlock(&s->exec_mx);
    return r;
}

// Le sessioni ferme (e le loro transazioni, con i lock) si chiudono ogni secondo anche senza richieste HTTP
// (CR-M10: prima solo la richiesta successiva all'API lo faceva, e un client MySQL in attesa del lock non la manda).
// Thread a parte: db_session_end può aspettare il motore, il ciclo che accetta le connessioni no
#ifdef _WIN32
static DWORD WINAPI reaper_main(LPVOID arg)
#else
static void* reaper_main(void* arg)
#endif
{
    SvServer* s = arg;
    while (!s->stop) {
        for (int i = 0; i < 10 && !s->stop; i++) sleep_ms(100);
        if (s->stop) break;
        mx_lock(&s->exec_mx);
        expire_sessions(s);
        mx_unlock(&s->exec_mx);
    }
    return 0;
}

void reaper_start(SvServer* s) {
#ifdef _WIN32
    s->reaper = CreateThread(NULL, 0, reaper_main, s, 0, NULL);
    s->reaper_on = s->reaper != NULL;
#else
    s->reaper_on = pthread_create(&s->reaper, NULL, reaper_main, s) == 0;
#endif
}

void reaper_join(SvServer* s) {
    if (!s->reaper_on) return;
    s->stop = 1;
#ifdef _WIN32
    WaitForSingleObject(s->reaper, INFINITE);
    CloseHandle(s->reaper);
#else
    pthread_join(s->reaper, NULL);
#endif
    s->reaper_on = false;
}

// POST /api/v1/sessions (nuova) | DELETE /api/v1/sessions/ID (chiusa, transazione annullata)
void handle_sessions(SvServer* s, Request* rq, Response* rs, const char* rest) {
    if (!strcmp(rq->method, "POST") && !rest[0]) {
        mx_lock(&s->exec_mx);
        expire_sessions(s);
        SvSess* x = NULL;
        for (int i = 0; i < SV_MAX_SESSIONS && !x; i++) if (!s->sess[i].db) x = &s->sess[i];
        if (x && sv_random_token(x->id, 16) && (x->db = db_session_new())) {
            snprintf(x->user, sizeof(x->user), "%s", rq->user);
            x->last_ms = now_ms();
            rs->status = 200;
            jb_printf(&rs->body, "{\"ok\":true,\"session\":\"%s\",\"idle_timeout_s\":%d,\"transaction_idle_timeout_s\":%d}",
                      x->id, SESSION_IDLE_MS / 1000, TX_IDLE_MS / 1000);
        } else {
            if (x) memset(x, 0, sizeof(*x));
            json_error(rs, 503, "too many open sessions (max %d): close some with DELETE", SV_MAX_SESSIONS);
        }
        mx_unlock(&s->exec_mx);
        return;
    }
    if (!strcmp(rq->method, "DELETE") && rest[0] == '/' && rest[1]) {
        SvSess* x = find_session(s, rest + 1);
        if (!x || strcmp(x->user, rq->user)) { json_error(rs, 404, "session not found"); return; }
        mx_lock(&s->exec_mx);
        db_session_end(x->db);                   // una transazione aperta viene annullata
        memset(x, 0, sizeof(*x));
        mx_unlock(&s->exec_mx);
        rs->status = 200;
        jb_lit(&rs->body, "{\"ok\":true}");
        return;
    }
    json_error(rs, 405, "use POST /api/v1/sessions or DELETE /api/v1/sessions/ID");
}

// tutti gli statement cominciano con SELECT o WITH (dopo spazi e commenti)? Il motore lo ricontrolla
static bool reads_only(const char* script, const SqlRange* ranges, int n) {
    int any = 0;
    for (int k = 0; k < n; k++) {
        if (!ranges[k].has_code) continue;
        const char* p = script + ranges[k].code_start;
        while (isspace((unsigned char)*p)) p++;
        if (strncasecmp(p, "SELECT", 6) && strncasecmp(p, "WITH", 4)) return false;
        char c = p[toupper((unsigned char)p[0]) == 'S' ? 6 : 4];
        if (isalnum((unsigned char)c) || c == '_') return false;
        any++;
    }
    return any > 0;
}

// PD4: una query lenta (almeno long_query_ms) conta in Slow_queries e, con --slow-log, finisce nel file nel formato
// di MySQL, così mysqldumpslow e pt-query-digest lo leggono:
//   # Time: 2026-12-21T20:01:02  # User@Host: anna[anna] @  [127.0.0.1]  # Query_time: ...  SET timestamp=...; SQL;
void slow_stmt(SvServer* s, const char* client, const char* user, const char* stmt, double ms, long long rows) {
    if (ms < s->cfg.long_query_ms) return;
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char when[32];
    strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%S", &tmv);
    const char* u = user && user[0] ? user : "root";
    while (isspace((unsigned char)*stmt)) stmt++;
    size_t n = strlen(stmt);
    while (n > 0 && (isspace((unsigned char)stmt[n - 1]) || stmt[n - 1] == ';')) n--;
    mx_lock(&s->conn_mx);
    s->n_slow++;
    if (s->slow) {
        fprintf(s->slow, "# Time: %s\n# User@Host: %s[%s] @  [%s]\n# Query_time: %.6f  Lock_time: 0.000000 Rows_sent: %lld  Rows_examined: 0\n"
                         "SET timestamp=%lld;\n%.*s;\n", when, u, u, client ? client : "", ms / 1000.0, rows, (long long)t, (int)n, stmt);
        fflush(s->slow);
    }
    mx_unlock(&s->conn_mx);
}

// registro di audit: una riga per ogni istruzione che può cambiare qualcosa (anche se fallisce)
//   2026-11-11 17:20:01  127.0.0.1  anna  shop  ok 3 rows  INSERT INTO ...
void audit_stmt(SvServer* s, const Response* rs, const char* user, const char* stmt, const QueryResult* r) {
    if (!s->audit) return;
    const char* p = stmt;
    while (isspace((unsigned char)*p)) p++;
    // le letture pure non vanno nel registro; il tipo lo decide il parser (P2.7), non la prima parola
    if (r && r->success && db_statement_is_read(p)) return;
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char when[32], text[1024];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tmv);
    one_line(text, sizeof(text), p);
    const char* db = db_current_database();
    if (r && r->success)
        fprintf(s->audit, "%s  %s  %s  %s  ok %lld rows  %s\n", when, rs->client[0] ? rs->client : "-", user && user[0] ? user : "root",
                db && db[0] ? db : "-", r->rows_affected, text);
    else {
        char e[200];
        one_line(e, sizeof(e), r ? r->error : "out of memory");
        fprintf(s->audit, "%s  %s  %s  %s  ERROR %s  %s\n", when, rs->client[0] ? rs->client : "-", user && user[0] ? user : "root",
                db && db[0] ? db : "-", e, text);
    }
    fflush(s->audit);
    s->audit_dirty = true;
}

// il registro di audit su disco al massimo un secondo dopo l'ultima riga (P2.7): fsync dal ciclo di
// accept, solo se exec_mx è libero (mai in attesa dietro un'istruzione lunga)
void audit_sync_tick(SvServer* s) {
    if (!s->audit || now_ms() - s->audit_synced_ms < 1000) return;
    if (!mx_trylock(&s->exec_mx)) return;
    if (s->audit_dirty) {
        fflush(s->audit);
#ifdef _WIN32
        _commit(_fileno(s->audit));
#else
        if (fsync(fileno(s->audit)) != 0) {}
#endif
        s->audit_dirty = false;
    }
    mx_unlock(&s->exec_mx);
    s->audit_synced_ms = now_ms();
}

// esegue lo script (già con i parametri) nel database indicato e scrive la risposta;
// sql_for_log: il testo originale, con i segnaposto, per il registro. Libera script.
static void run_script(SvServer* s, Response* rs, char* script, const char* sql_for_log, const char* dbname,
                       bool want_tx, const JsonOpts* jo, const char* user, SvSess* ss) {
    int len = (int)strlen(script), cap = 64, nst;
    SqlRange* ranges = NULL;
    for (;;) {                                  // quanti statement: si raddoppia finché bastano
        free(ranges);
        ranges = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!ranges) { free(script); json_error(rs, 500, "out of memory"); return; }
        nst = sql_split(script, len, ranges, cap);
        if (nst < cap) break;
        cap *= 2;
    }

    double t0 = now_ms();
    one_line(rs->detail, sizeof(rs->detail), sql_for_log);   // con i '?': i valori dei parametri non finiscono nel registro
    JsonBuf res = {0}, *b = &res;               // i risultati; la risposta si compone alla fine
    bool failed = false, first = true;
    char errmsg[1100] = "";
    int err_stmt = -1, err_line = 0, err_col = 0;
    const char* warning = NULL;
    bool session_tx = false;
    // solo SELECT, senza sessione né transazione: in parallelo con le altre letture
    bool parallel = !ss && !want_tx && reads_only(script, ranges, nst);
    if (parallel) {
        int idx = 0;
        for (int k = 0; k < nst; k++) {
            if (!ranges[k].has_code) continue;
            int a = ranges[k].code_start, e = ranges[k].end;
            char saved = script[e];
            script[e] = '\0';
            bool refused = false;
            double q0 = now_ms();
            QueryResult* r = db_execute_readonly(script + a, dbname, user, s->cfg.timeout_ms, &refused);
            if (!refused) slow_stmt(s, rs->client, user, script + a, now_ms() - q0, r && r->success ? r->num_rows : 0);
            script[e] = saved;
            if (refused) { parallel = false; break; }   // la via normale rifà tutto (sono solo letture)
            if (!r->success) {
                failed = true;
                err_stmt = idx;
                if (strstr(r->error, "time limit")) snprintf(errmsg, sizeof(errmsg), "the request took longer than %d ms and was stopped", s->cfg.timeout_ms);
                else snprintf(errmsg, sizeof(errmsg), "%s", r->error);
                err_line = r->error_line > 0 ? line_of(script, a) + r->error_line - 1 : line_of(script, a);
                if (r->error_line > 0) err_col = r->error_col;
                db_result_free(r);
                break;
            }
            if (!first) jb_lit(b, ",");
            first = false;
            int nr = r->num_rows;
            if (!result_json(b, r, jo)) db_result_free(r);
            rs->rows += jo->max_rows > 0 && nr > jo->max_rows ? jo->max_rows : nr;
            idx++;
        }
        if (!parallel) {                        // si ricomincia per la via normale
            free(res.data);
            memset(&res, 0, sizeof(res));
            failed = false; first = true; errmsg[0] = '\0'; err_stmt = -1; err_line = err_col = 0;
            rs->rows = 0;
        }
    }
    if (!parallel) {
    exec_begin(s);
    expire_sessions(s);
    // senza sessione la richiesta ha una sessione sua (transazione e lock propri), chiusa alla fine
    DbSession* tmp = ss ? NULL : db_session_new_temp();
    DbSession* ds = ss ? ss->db : tmp;
    if (!ss && !tmp) { exec_end(s); free(ranges); free(script); json_error(rs, 500, "out of memory"); return; }
    // un'altra sessione è dentro il motore: si dorme finché esce (nessun polling), al massimo SESSION_WAIT_MS
    for (double w0 = now_ms();;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter(ds)) break;
        exec_end(s);
        if (now_ms() - w0 >= SESSION_WAIT_MS) {
            free(ranges);
            free(script);
            if (tmp) db_session_end(tmp);
            json_error(rs, 409, "the engine is busy: retry");
            return;
        }
        db_session_wait(seq, 200);
        exec_begin(s);
        expire_sessions(s);
    }
    // permessi dell'utente della richiesta (vuoto = root), solo per gli statement di questa richiesta
    if (!db_set_user(user)) {
        db_session_leave(ds);
        if (tmp) db_session_end(tmp);
        exec_end(s);
        free(ranges);
        free(script);
        json_error(rs, 401, "user '%s' no longer exists", user ? user : "");
        return;
    }
    // il database corrente si ripristina alla fine: una richiesta non cambia quello delle successive
    char prev_db[SV_MAX_NAME_LEN] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev_db, sizeof(prev_db), "%s", cur);


    if (dbname[0]) {
        char use[96];
        snprintf(use, sizeof(use), "USE `%.64s`", dbname);     // valid_ident: al massimo 64 caratteri ASCII
        QueryResult* r = db_execute(use);
        if (!r || !r->success) {
            failed = true;
            snprintf(errmsg, sizeof(errmsg), "%s", r ? r->error : "out of memory");
        }
        db_result_free(r);
    }
    if (!failed && want_tx && !db_begin()) {
        failed = true;
        snprintf(errmsg, sizeof(errmsg), "cannot start a transaction");
    }
    int idx = 0;
    for (int k = 0; !failed && k < nst; k++) {
        if (!ranges[k].has_code) continue;
        int a = ranges[k].code_start, e = ranges[k].end;
        char saved = script[e];
        script[e] = '\0';
        double q0 = now_ms();
        QueryResult* r = db_execute(script + a);
        slow_stmt(s, rs->client, user, script + a, now_ms() - q0, r && r->success ? (r->num_cols > 0 ? r->num_rows : r->rows_affected) : 0);
        audit_stmt(s, rs, user, script + a, r);
        script[e] = saved;
        bool timeout = exec_timed_out(s);
        if (!r || !r->success || timeout) {
            failed = true;
            err_stmt = idx;
            if (timeout) snprintf(errmsg, sizeof(errmsg), "the request took longer than %d ms and was stopped", s->cfg.timeout_ms);
            else snprintf(errmsg, sizeof(errmsg), "%s", r ? r->error : "out of memory");
            if (r && r->error_line > 0) { err_line = line_of(script, a) + r->error_line - 1; err_col = r->error_col; }
            else err_line = line_of(script, a);
        } else {
            if (!first) jb_lit(b, ",");
            first = false;
            int nr = r->num_rows;
            if (result_json(b, r, jo)) r = NULL;                // passato a un cursore
            rs->rows += jo->max_rows > 0 && nr > jo->max_rows ? jo->max_rows : nr;
        }
        db_result_free(r);
        idx++;
    }
    if (want_tx) {
        if (failed) { if (in_transaction()) db_rollback(); }
        else if (!db_commit()) { failed = true; snprintf(errmsg, sizeof(errmsg), "COMMIT failed"); }
    }
    if (ss) {                                   // la sessione conserva database e transazione
        session_tx = in_transaction();
        db_session_leave(ss->db);
        ss->last_ms = now_ms();
        prev_db[0] = '\0';
    } else if (in_transaction()) {              // BEGIN senza COMMIT: la richiesta è un'unità chiusa
        db_rollback();
        warning = failed ? "the open transaction was rolled back"
                         : "a transaction was left open and has been rolled back (end it with COMMIT)";
    }
    db_set_user(NULL);
    if (tmp) {                                  // la sessione della richiesta finisce qui (lock compresi)
        // come prima delle sessioni temporanee: senza un database corrente, il primo USE resta
        char keep[SV_MAX_NAME_LEN] = "";
        const char* now_db = db_current_database();
        if (!prev_db[0] && now_db) snprintf(keep, sizeof(keep), "%s", now_db);
        db_session_leave(tmp);
        db_session_end(tmp);
        prev_db[0] = '\0';
        if (keep[0] && !db_current_database()) {
            char use[SV_MAX_NAME_LEN + 8];
            snprintf(use, sizeof(use), "USE `%s`", keep);
            db_result_free(db_execute(use));
        }
    }
    cur = db_current_database();
    if (prev_db[0] && (!cur || strcmp(cur, prev_db))) {
        char use[SV_MAX_NAME_LEN + 8];
        snprintf(use, sizeof(use), "USE `%s`", prev_db);
        db_result_free(db_execute(use));        // fallisce solo se il database è stato eliminato
    }
    exec_end(s);
    }

    b = &rs->body;
    jb_raw(b, failed ? "{\"ok\":false,\"results\":[" : "{\"ok\":true,\"results\":[", failed ? 23 : 22);
    if (res.data) jb_raw(b, res.data, res.len);
    if (res.oom) b->oom = true;
    free(res.data);
    jb_lit(b, "]");
    if (failed) {
        one_line(rs->detail, sizeof(rs->detail), errmsg);
        jb_lit(b, ",\"error\":{\"message\":");
        jb_str(b, errmsg);
        if (err_stmt >= 0) jb_printf(b, ",\"statement\":%d,\"line\":%d", err_stmt, err_line);
        if (err_stmt >= 0 && err_col > 0) jb_printf(b, ",\"column\":%d", err_col);
        jb_lit(b, "}");
    }
    if (warning) { jb_lit(b, ",\"warning\":"); jb_str(b, warning); }
    if (ss) jb_printf(b, ",\"session\":{\"id\":\"%s\",\"in_transaction\":%s}", ss->id, session_tx ? "true" : "false");
    jb_printf(b, ",\"time_ms\":%.3f}", now_ms() - t0);
    rs->status = failed ? 400 : 200;
    if (b->oom) json_error(rs, 500, "result too large for memory");
    free(ranges);
    free(script);
}

// legge una richiesta /query (JSON o SQL puro); false = errore già scritto in rs.
// *root riceve l'albero JSON (lo libera chi chiama, anche in caso di errore)
static bool read_query_request(SvServer* s, Request* rq, Response* rs, JsonVal** root, const char** sql,
                               char* dbname, size_t dbn, const JsonVal** params, bool* want_tx, JsonOpts* jo,
                               char* cursor, size_t curn) {
    bool* objects = &jo->objects;
    cursor[0] = '\0';
    char err[512];
    char ct[256];
    snprintf(ct, sizeof(ct), "%s", rq->content_type);
    for (char* p = ct; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strncmp(ct, "text/plain", 10) || !strncmp(ct, "application/sql", 15)) {
        // corpo = SQL; database e formato nella query string
        *sql = rq->body;
        query_param(rq->query, "database", dbname, dbn);
        char f[32];
        if (query_param(rq->query, "rows", f, sizeof(f))) *objects = !strcmp(f, "objects");
        if (query_param(rq->query, "max_rows", f, sizeof(f))) jo->max_rows = atoll(f);
        if (query_param(rq->query, "big_ints", f, sizeof(f))) jo->big_str = !strcmp(f, "string");
        query_param(rq->query, "cursor", cursor, curn);
        if (cursor[0]) return true;
    } else if (!ct[0] || !strncmp(ct, "application/json", 16)) {
        *root = json_parse(rq->body, rq->body_len, err, sizeof(err));
        if (!*root) { json_error(rs, 400, "invalid JSON: %s", err); return false; }
        if ((*root)->type != JSON_OBJECT) { json_error(rs, 400, "the body must be a JSON object"); return false; }
        const JsonVal* v = json_get(*root, "max_rows");
        if (v && v->type == JSON_NUMBER) jo->max_rows = (long long)v->number;
        else if (v && v->type != JSON_NULL) { json_error(rs, 400, "\"max_rows\" must be a number"); return false; }
        v = json_get(*root, "big_ints");
        if (v && v->type == JSON_STRING) jo->big_str = !strcmp(v->str, "string");
        v = json_get(*root, "cursor");
        if (v && v->type == JSON_STRING) { snprintf(cursor, curn, "%s", v->str); return true; }
        v = json_get(*root, "sql");
        if (!v || v->type != JSON_STRING) { json_error(rs, 400, "missing \"sql\" (string)"); return false; }
        if (memchr(v->str, '\0', v->len)) { json_error(rs, 400, "\"sql\" cannot contain NUL characters"); return false; }
        *sql = v->str;
        v = json_get(*root, "database");
        if (v && v->type == JSON_STRING) snprintf(dbname, dbn, "%s", v->str);
        else if (v && v->type != JSON_NULL) { json_error(rs, 400, "\"database\" must be a string"); return false; }
        *params = json_get(*root, "params");
        if (*params && (*params)->type == JSON_NULL) *params = NULL;
        if (*params && (*params)->type != JSON_ARRAY) { json_error(rs, 400, "\"params\" must be an array"); return false; }
        if (*params && (*params)->count > MAX_PARAMS) { json_error(rs, 400, "too many params (max %d)", MAX_PARAMS); return false; }
        v = json_get(*root, "transaction");
        *want_tx = v && v->type == JSON_BOOL && v->boolean;
        v = json_get(*root, "rows");
        if (v && v->type == JSON_STRING) *objects = !strcmp(v->str, "objects");
    } else {
        json_error(rs, 415, "use Content-Type application/json or text/plain");
        return false;
    }
    if (!dbname[0] && s->default_db) snprintf(dbname, dbn, "%s", s->default_db);
    if (dbname[0] && !valid_ident(dbname)) { json_error(rs, 400, "invalid database name"); return false; }
    return true;
}

void handle_query(SvServer* s, Request* rq, Response* rs) {
    JsonVal* root = NULL;
    const char* sql = NULL;
    const JsonVal* params = NULL;
    char dbname[128] = "", cursor[64];
    bool want_tx = false;
    JsonOpts jo = { .s = s, .user = rq->user };
    if (read_query_request(s, rq, rs, &root, &sql, dbname, sizeof(dbname), &params, &want_tx, &jo, cursor, sizeof(cursor))) {
        if (jo.max_rows < 0) { json_free(root); json_error(rs, 400, "\"max_rows\" must be positive"); return; }
        if (cursor[0]) { handle_cursor(s, rs, cursor, jo.max_rows, rq->user); json_free(root); return; }
        char err[512];
        char* script = bind_params(sql, params, err, sizeof(err));
        if (!script) json_error(rs, 400, "%s", err);
        else {
            SvSess* ss = NULL;
            if (rq->session[0]) {
                ss = find_session(s, rq->session);
                if (!ss) { free(script); json_free(root); json_error(rs, 404, "session not found or expired: create one with POST /api/v1/sessions"); return; }
                if (strcmp(ss->user, rq->user)) { free(script); json_free(root); json_error(rs, 403, "this session belongs to another user"); return; }
            }
            run_script(s, rs, script, sql, dbname, want_tx, &jo, rq->user, ss);   // libera script
        }
    }
    json_free(root);
}

// ── endpoint salvati: /api/v1/endpoints[/nome] ──────────────────
// Una query con un nome, salvata nella tabella api_endpoints del database:
//   CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, sql TEXT NOT NULL,
//                               access VARCHAR(10) NOT NULL DEFAULT 'token', description VARCHAR(200));
// GET / POST /api/v1/endpoints/nome?database=db&param=valore esegue lo SQL legando i :param
// (dalla query string o da un oggetto JSON nel corpo). access = 'public': chiamabile senza token e
// da qualsiasi sito (per una pagina pubblica); 'token': come il resto dell'API.

#define ENDPOINTS_TABLE "api_endpoints"

// 1 = trovato, 0 = non esiste (o manca la tabella), -1 = errore (database inesistente, ...)
int endpoint_lookup(SvServer* s, const char* db, const char* name, char** sql_out, bool* is_public,
                           char* runas, size_t runas_n, char* err, size_t errn) {
    *sql_out = NULL;
    *is_public = false;
    runas[0] = '\0';
    DbSession* es = engine_enter(s);
    char prev[SV_MAX_NAME_LEN] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    char q[300];
    snprintf(q, sizeof(q), "USE `%.64s`", db);
    QueryResult* r = db_execute(q);
    int found = -1;
    if (!r || !r->success) snprintf(err, errn, "database '%.64s' not found", db);
    else {
        db_result_free(r);
        // definer (dalla 1.3): chi ha salvato la riga, scritto dal motore; le tabelle di prima non l'hanno
        snprintf(q, sizeof(q), "SELECT `sql`, `access`, `definer` FROM " ENDPOINTS_TABLE " WHERE `name` = '%.64s'", name);
        r = db_execute(q);
        if (!r || !r->success) {
            db_result_free(r);
            snprintf(q, sizeof(q), "SELECT `sql`, `access`, NULL FROM " ENDPOINTS_TABLE " WHERE `name` = '%.64s'", name);
            r = db_execute(q);
        }
        if (!r || !r->success) found = 0;                       // nessuna tabella api_endpoints
        else if (r->num_rows == 0) found = 0;
        else {
            const Cell* c = r->rows[0].cells;
            bool pub = !c[1].is_null && !strcasecmp(c[1].value, "public"), may_public = false;
            // con i permessi di chi l'ha salvato, mai più di quelli
            if (!db_endpoint_runas(db, c[2].is_null ? NULL : c[2].value, runas, runas_n, &may_public, err, errn)) found = -2;
            else {
                found = 1;
                *sql_out = strdup(c[0].is_null ? "" : c[0].value);
                *is_public = pub && may_public;               // pubblico solo se salvato da un amministratore
            }
        }
    }
    db_result_free(r);
    cur = db_current_database();
    if (prev[0] && (!cur || strcmp(cur, prev))) { snprintf(q, sizeof(q), "USE `%s`", prev); db_result_free(db_execute(q)); }
    engine_leave(s, es);
    return found;
}

// la chiave è già nell'oggetto JSON in costruzione? (vale la prima occorrenza)
static bool seen_key(const JsonBuf* j, const char* key) {
    JsonBuf k = {0};
    jb_str(&k, key);
    jb_lit(&k, ":");
    bool seen = j->data && k.data && strstr(j->data, k.data) != NULL;
    free(k.data);
    return seen;
}

// parametri dalla query string ("max=10&nome=pane", tranne database e rows): numeri come numeri
static JsonVal* query_params_json(const char* q) {
    JsonBuf j = {0};
    jb_lit(&j, "{");
    int n = 0;
    while (*q) {
        const char* amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        const char* eq = memchr(q, '=', seg);
        char key[128], val[2048];
        if (eq && url_decode(q, (size_t)(eq - q), key, sizeof(key), true) > 0 &&
            url_decode(eq + 1, seg - (size_t)(eq - q) - 1, val, sizeof(val), true) >= 0 &&
            strcmp(key, "database") && strcmp(key, "rows") && strcmp(key, "max_rows") && strcmp(key, "big_ints") &&
            !seen_key(&j, key)) {
            if (n++) jb_lit(&j, ",");
            jb_str(&j, key);
            jb_lit(&j, ":");
            if (is_json_number(val)) jb_raw(&j, val, strlen(val));
            else jb_str(&j, val);
        }
        q += seg + (amp ? 1 : 0);
    }
    jb_lit(&j, "}");
    char err[64];
    JsonVal* v = j.oom ? NULL : json_parse(j.data, j.len, err, sizeof(err));
    free(j.data);
    return v;
}

void handle_endpoint(SvServer* s, Request* rq, Response* rs, const char* name, const char* db, const char* sql,
                            const char* runas) {
    char err[512];
    JsonVal* params = NULL;
    bool objects = true;
    char f[32];
    if (query_param(rq->query, "rows", f, sizeof(f))) objects = strcmp(f, "arrays") != 0;
    if (!strcmp(rq->method, "POST") && rq->body_len > 0) {
        params = json_parse(rq->body, rq->body_len, err, sizeof(err));
        if (!params) { json_error(rs, 400, "invalid JSON: %s", err); return; }
        if (params->type != JSON_OBJECT) { json_free(params); json_error(rs, 400, "the body must be a JSON object of parameters"); return; }
    } else {
        params = query_params_json(rq->query);
        if (!params) { json_error(rs, 400, "invalid parameters"); return; }
    }
    char* script = bind_params(sql, params, err, sizeof(err));
    json_free(params);
    if (!script) { json_error(rs, 400, "endpoint '%s': %s", name, err); return; }
    char label[200];
    snprintf(label, sizeof(label), "endpoint %.60s: %.120s", name, sql);
    JsonOpts jo = { .objects = objects, .s = s, .user = rq->user };
    char f2[32];
    if (query_param(rq->query, "max_rows", f2, sizeof(f2))) jo.max_rows = atoll(f2);
    if (query_param(rq->query, "big_ints", f2, sizeof(f2))) jo.big_str = !strcmp(f2, "string");
    if (jo.max_rows < 0) jo.max_rows = 0;
    run_script(s, rs, script, label, db, true, &jo, runas[0] ? runas : NULL, NULL);   // sempre atomico; con i permessi di chi l'ha salvato
}

void handle_endpoint_list(SvServer* s, Request* rq, Response* rs, const char* db) {
    DbSession* es = engine_enter(s);
    char prev[SV_MAX_NAME_LEN] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    char q[200];
    snprintf(q, sizeof(q), "USE `%.64s`", db);
    QueryResult* r = db_execute(q);
    if (!r || !r->success) { db_result_free(r); r = NULL; json_error(rs, 404, "database '%s' not found", db); }
    else {
        db_result_free(r);
        r = db_execute("SELECT `name`, `access`, `sql`, `description` FROM " ENDPOINTS_TABLE " ORDER BY `name`");
        JsonBuf* b = &rs->body;
        rs->status = 200;
        jb_lit(b, "{\"ok\":true,\"database\":");
        jb_str(b, db);
        jb_lit(b, ",\"endpoints\":[");
        for (int i = 0; r && r->success && i < r->num_rows; i++) {
            const Cell* c = r->rows[i].cells;
            if (i) jb_lit(b, ",");
            jb_lit(b, "{\"name\":"); jb_str(b, c[0].value);
            jb_lit(b, ",\"access\":"); jb_str(b, c[1].is_null ? "token" : c[1].value);
            jb_lit(b, ",\"sql\":"); jb_str(b, c[2].is_null ? "" : c[2].value);
            jb_lit(b, ",\"description\":"); if (c[3].is_null) jb_lit(b, "null"); else jb_str(b, c[3].value);
            jb_lit(b, "}");
        }
        jb_lit(b, "]}");
    }
    db_result_free(r);
    cur = db_current_database();
    if (prev[0] && (!cur || strcmp(cur, prev))) { snprintf(q, sizeof(q), "USE `%s`", prev); db_result_free(db_execute(q)); }
    engine_leave(s, es);
    (void)rq;
}

// ── catalogo: /api/v1/databases[/db/tables[/t]] ─────────────────

// con gli utenti (--users) si vede solo ciò su cui si ha qualche permesso; il resto è "not found"
void handle_catalog(SvServer* s, const char* user, const char* rest, Response* rs) {
    char parts[3][128] = { "", "", "" };
    int np = 0;
    while (*rest == '/') rest++;
    while (*rest && np < 4) {
        const char* sl = strchr(rest, '/');
        size_t l = sl ? (size_t)(sl - rest) : strlen(rest);
        if (np == 3 || l >= sizeof(parts[0])) { json_error(rs, 404, "not found"); return; }
        memcpy(parts[np], rest, l);
        parts[np][l] = '\0';
        np++;
        rest += l;
        while (*rest == '/') rest++;
    }
    JsonBuf* b = &rs->body;
    rs->status = 200;
    mx_lock(&s->exec_mx);
    if (np == 0) {
        NameList* nl = db_list_databases();
        jb_lit(b, "{\"ok\":true,\"databases\":[");
        for (int i = 0, n = 0; nl && i < nl->count; i++) {
            if (!db_user_can_see(user, nl->names[i], NULL)) continue;
            if (n++) jb_lit(b, ",");
            jb_str(b, nl->names[i]);
        }
        jb_lit(b, "]}");
        db_namelist_free(nl);
    } else if (np == 2 && !strcmp(parts[1], "tables")) {
        bool vis = db_user_can_see(user, parts[0], NULL);
        NameList* tl = vis ? db_list_tables(parts[0]) : NULL;
        NameList* vl = vis ? db_list_views(parts[0]) : NULL;
        if (!tl) json_error(rs, 404, "database '%s' not found", parts[0]);
        else {
            jb_lit(b, "{\"ok\":true,\"database\":");
            jb_str(b, parts[0]);
            jb_lit(b, ",\"tables\":[");
            for (int i = 0, n = 0; i < tl->count; i++) {
                if (!db_user_can_see(user, parts[0], tl->names[i])) continue;
                if (n++) jb_lit(b, ",");
                jb_str(b, tl->names[i]);
            }
            jb_lit(b, "],\"views\":[");
            for (int i = 0, n = 0; vl && i < vl->count; i++) {
                if (!db_user_can_see(user, parts[0], vl->names[i])) continue;
                if (n++) jb_lit(b, ",");
                jb_str(b, vl->names[i]);
            }
            jb_lit(b, "]}");
        }
        db_namelist_free(tl);
        db_namelist_free(vl);
    } else if (np == 3 && !strcmp(parts[1], "tables")) {
        int nc = 0;
        ColumnInfo* cols = db_user_can_see(user, parts[0], parts[2]) ? db_list_columns(parts[0], parts[2], &nc) : NULL;
        if (!cols) json_error(rs, 404, "table '%s.%s' not found", parts[0], parts[2]);
        else {
            jb_lit(b, "{\"ok\":true,\"database\":");
            jb_str(b, parts[0]);
            jb_lit(b, ",\"table\":");
            jb_str(b, parts[2]);
            jb_lit(b, ",\"columns\":[");
            for (int i = 0; i < nc; i++) {
                if (i) jb_lit(b, ",");
                jb_lit(b, "{\"name\":");      jb_str(b, cols[i].name);
                jb_lit(b, ",\"type\":");      jb_str(b, cols[i].type);
                jb_printf(b, ",\"nullable\":%s,\"primary_key\":%s,\"auto_increment\":%s",
                          cols[i].nullable ? "true" : "false", cols[i].primary_key ? "true" : "false",
                          cols[i].auto_increment ? "true" : "false");
                jb_lit(b, ",\"default\":");
                if (cols[i].default_val[0]) jb_str(b, cols[i].default_val); else jb_lit(b, "null");
                jb_lit(b, "}");
            }
            jb_lit(b, "]");
            char* create = db_get_create_statement(parts[0], parts[2]);
            if (create) { jb_lit(b, ",\"create\":"); jb_str(b, create); db_free_string(create); }
            jb_lit(b, "}");
            db_columns_free(cols, nc);
        }
    } else json_error(rs, 404, "not found");
    mx_unlock(&s->exec_mx);
}


// RT1, query reattive: POST /api/v1/live con il corpo di /query (sql, database, params, rows). Controlla che siano
// solo letture e restituisce lo script con i parametri (lo libera chi chiama); NULL = errore già scritto in rs
char* live_query_prepare(SvServer* s, Request* rq, Response* rs, char* dbname, size_t dbn, bool* objects) {
    JsonVal* root = NULL;
    const char* sql = NULL;
    const JsonVal* params = NULL;
    char cursor[64];
    bool want_tx = false;
    JsonOpts jo = { .s = s, .user = rq->user };
    char* script = NULL;
    if (read_query_request(s, rq, rs, &root, &sql, dbname, dbn, &params, &want_tx, &jo, cursor, sizeof(cursor))) {
        char err[512];
        if (cursor[0] || jo.max_rows || want_tx) json_error(rs, 400, "a live query takes no cursor, max_rows or transaction: use LIMIT");
        else if (!(script = bind_params(sql, params, err, sizeof(err)))) json_error(rs, 400, "%s", err);
        else {
            SqlRange rg[8];
            int n = sql_split(script, (int)strlen(script), rg, 8);
            if (n >= 8 || !reads_only(script, rg, n)) {
                free(script);
                script = NULL;
                json_error(rs, 400, "a live query must be a SELECT (or WITH ... SELECT)");
            }
        }
        *objects = jo.objects;
    }
    json_free(root);
    return script;
}

// esegue la query reattiva come /query; la risposta JSON in out->body (status 200 o 400)
void live_query_run(SvServer* s, Response* out, const char* script, const char* dbname, bool objects, const char* user) {
    JsonOpts jo = { .objects = objects, .s = s, .user = user };
    char* copy = strdup(script);
    if (!copy) { json_error(out, 500, "out of memory"); return; }
    run_script(s, out, copy, script, dbname, false, &jo, user, NULL);   // libera copy
}
