// Valutazione delle espressioni: variabili dell'utente e di sistema, sequenze, ricerca full-text, date, funzioni di
// MySQL, aggregati, eval_expr. Separato da executor.c (CR-M6); tipi condivisi in exec_int.h
#include "exec_int.h"
#include <stdarg.h>

// ── valutazione ──

// nome della funzione SQL f uguale al letterale lit? Prima la lunghezza (costante) e il primo carattere, poi memcmp:
// le catene di centinaia di confronti per riga diventano quasi solo confronti fra interi (CR-M2)


int utf8_chars(const char* s) {
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

// byte di inizio del carattere numero ci (0-based) nel testo s
const char* utf8_at(const char* s, int ci) {
    while (*s && ci > 0) { s++; while (((unsigned char)*s & 0xC0) == 0x80) s++; ci--; }
    return s;
}

// Testi calcolati più lunghi del buffer di EvalVal (CONCAT, REPLACE, ...): copiati in un'arena
// che vive quanto lo statement (liberata quando executor_run torna al livello più esterno).
#define EV_TEXT_MAX SV_MAX_TEXT_BYTES
// per-thread: preparazione all'esecuzione in parallelo (ogni thread ha la sua arena e la sua profondità)
static _Thread_local Arena g_text_arena;
Arena* text_arena(void) { return &g_text_arena; }
_Thread_local int   g_run_depth;

// copia s nell'arena (o nel buffer se ci sta); false se troppo lungo o senza memoria
bool ev_text_long(EvalVal* out, const char* s, size_t n) {
    if (n <= EV_STR_MAX) return ev_text(out, s, n);
    if (n > EV_TEXT_MAX) return false;
    char* p = arena_alloc(&g_text_arena, n + 1);
    if (!p) return false;
    memcpy(p, s, n);
    p[n] = '\0';
    out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->is_unsigned = false;
    out->str = p;
    return true;
}

void ev_set_text(EvalCtx* c, EvalVal* out, const char* s, size_t n) {
    if (!ev_text_long(out, s, n)) {
        ctx_error(c, "%s", n > EV_TEXT_MAX ? "String result longer than 16 MB" : "Out of memory");
        ev_null(out);
    }
}

// ── variabili di sessione (@x) ───────────────────────────────────
// Ogni sessione ha le sue (db_api le scambia con executor_set_uservars); i nomi non distinguono
// maiuscole e minuscole, come in MySQL. Una variabile mai assegnata vale NULL.
typedef struct { char name[64]; bool null, is_num, is_int; int64_t inum; double num; char* text; } UVar;   // text: anche dei DECIMAL
typedef struct { char name[64]; char* sql; } UPrep;
struct UserVars { UVar* v; int n, cap; UPrep* prep; int nprep; };
// Protezione: stato della sessione attiva, cambiato da db_api sotto db_lock; le letture parallele
// (db_execute_readonly) rifiutano le @variabili, quindi non lo toccano.
static UserVars* g_uvars;

UserVars* executor_uservars(void) { return g_uvars; }
void executor_set_uservars(UserVars* v) { g_uvars = v; }
void executor_uservars_free(UserVars* v) {
    if (!v) return;
    for (int i = 0; i < v->n; i++) free(v->v[i].text);
    free(v->v);
    for (int i = 0; i < v->nprep; i++) free(v->prep[i].sql);
    free(v->prep);
    if (g_uvars == v) g_uvars = NULL;           // prima di free: dopo, il valore di v è indeterminato (CR-B4)
    free(v);
}

static UVar* uservar_find(const char* name, bool create) {
    if (!g_uvars) {
        if (!create) return NULL;
        g_uvars = sv_calloc(1, sizeof(UserVars));
        if (!g_uvars) return NULL;
    }
    for (int i = 0; i < g_uvars->n; i++) if (!strcasecmp(g_uvars->v[i].name, name)) return &g_uvars->v[i];
    if (!create) return NULL;
    if (g_uvars->n == g_uvars->cap) {
        int nc = g_uvars->cap ? g_uvars->cap * 2 : 16;
        UVar* nv = sv_realloc(g_uvars->v, sizeof(UVar) * (size_t)nc);
        if (!nv) return NULL;
        g_uvars->v = nv;
        g_uvars->cap = nc;
    }
    UVar* u = &g_uvars->v[g_uvars->n++];
    memset(u, 0, sizeof(*u));
    sv_strlcpy(u->name, sizeof(u->name), name);
    u->null = true;
    return u;
}

void uservar_set(const char* name, const EvalVal* v) {
    UVar* u = uservar_find(name, true);
    if (!u) return;
    char* nt = NULL;
    // testo (anche di un numero DECIMAL, che tiene i suoi decimali: 115.00)
    if (!v->null && (!v->is_num || (v->str && !v->is_int))) { nt = sv_strdup(ev_s(v)); if (!nt) return; }
    free(u->text);
    u->text = nt;
    u->null = v->null;
    u->is_num = !v->null && v->is_num;
    u->is_int = u->is_num && v->is_int;
    u->inum = v->inum;
    u->num = v->num;
}

// PREPARE nome FROM '...': testo delle istruzioni preparate della sessione
bool executor_prepare_store(const char* name, const char* sql) {
    if (!g_uvars && !(g_uvars = sv_calloc(1, sizeof(UserVars)))) return false;
    char* dup = sv_strdup(sql);
    if (!dup) return false;
    for (int i = 0; i < g_uvars->nprep; i++)
        if (!strcasecmp(g_uvars->prep[i].name, name)) { free(g_uvars->prep[i].sql); g_uvars->prep[i].sql = dup; return true; }
    UPrep* np = sv_realloc(g_uvars->prep, sizeof(UPrep) * (size_t)(g_uvars->nprep + 1));
    if (!np) { free(dup); return false; }
    g_uvars->prep = np;
    sv_strlcpy(np[g_uvars->nprep].name, sizeof(np[0].name), name);
    np[g_uvars->nprep++].sql = dup;
    return true;
}
const char* executor_prepare_get(const char* name) {
    for (int i = 0; g_uvars && i < g_uvars->nprep; i++) if (!strcasecmp(g_uvars->prep[i].name, name)) return g_uvars->prep[i].sql;
    return NULL;
}
bool executor_prepare_drop(const char* name) {
    for (int i = 0; g_uvars && i < g_uvars->nprep; i++)
        if (!strcasecmp(g_uvars->prep[i].name, name)) {
            free(g_uvars->prep[i].sql);
            g_uvars->prep[i] = g_uvars->prep[--g_uvars->nprep];
            return true;
        }
    return false;
}
// valore di @nome come letterale SQL (NULL, numero, 'testo' con apici e backslash raddoppiati); malloc'd
char* executor_uservar_literal(const char* name) {
    UVar* u = uservar_find(name, false);
    if (!u || u->null) return sv_strdup("NULL");
    char b[64];
    if (u->is_num && !u->text) { if (u->is_int) snprintf(b, sizeof(b), "%lld", (long long)u->inum); else snprintf(b, sizeof(b), "%.17g", u->num); return sv_strdup(b); }
    if (u->is_num) return sv_strdup(u->text);
    const char* t = u->text ? u->text : "";
    char* o = sv_malloc(strlen(t) * 2 + 3);
    if (!o) return NULL;
    size_t k = 0;
    o[k++] = '\'';
    for (; *t; t++) { if (*t == '\'' || *t == '\\') o[k++] = *t; o[k++] = *t; }
    o[k++] = '\'';
    o[k] = '\0';
    return o;
}

static void uservar_get(const char* name, EvalVal* out) {
    UVar* u = uservar_find(name, false);
    if (!u || u->null) { ev_null(out); return; }
    if (u->is_int) { ev_int(out, u->inum); return; }
    if (u->is_num && !u->text) { ev_num(out, u->num); return; }
    if (u->is_num) { out->null = false; out->is_num = true; out->is_int = false; out->num = u->num; out->ci = false; out->str = u->text;
                     out->is_unsigned = false;
                     Dec ud; out->is_dec = u->text && dec_parse(u->text, &ud); return; }   // @v = 0.10: resta esatto
    out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false; out->is_unsigned = false;
    out->str = u->text ? u->text : "";
}

// variabili di sistema (@@x): i valori che il server MySQL di SegVault annuncia
const char* const SYSVARS[][2] = {
        { "version", "8.0.35-SegVault" }, { "version_comment", "SegVault" }, { "version_compile_os", "SegVault" },
        { "max_allowed_packet", "67108864" }, { "sql_mode", "" }, { "autocommit", "1" },
        { "character_set_client", "utf8mb4" }, { "character_set_connection", "utf8mb4" }, { "character_set_results", "utf8mb4" },
        { "character_set_server", "utf8mb4" }, { "character_set_database", "utf8mb4" }, { "collation_connection", "utf8mb4_general_ci" },
        { "collation_server", "utf8mb4_general_ci" }, { "collation_database", "utf8mb4_general_ci" }, { "wait_timeout", "28800" },
        { "interactive_timeout", "28800" }, { "lower_case_table_names", "1" }, { "transaction_isolation", "REPEATABLE-READ" },
        { "tx_isolation", "REPEATABLE-READ" }, { "transaction_read_only", "0" }, { "time_zone", "SYSTEM" }, { "system_time_zone", "UTC" },
        { "auto_increment_increment", "1" }, { "auto_increment_offset", "1" }, { "max_connections", "64" },
        { "default_storage_engine", "InnoDB" }, { "storage_engine", "InnoDB" }, { "sql_auto_is_null", "0" },
        { "sql_select_limit", "18446744073709551615" }, { "group_concat_max_len", "1024" }, { "max_sp_recursion_depth", "16" },
        { "hostname", "localhost" }, { "port", "3306" }, { "license", "MIT" }, { "warning_count", "0" }, { "error_count", "0" },
        { "foreign_key_checks", "ON" }, { "unique_checks", "ON" }, { "sql_safe_updates", "OFF" }, { "innodb_strict_mode", "ON" },
        { "explicit_defaults_for_timestamp", "ON" }, { "default_week_format", "0" }, { "div_precision_increment", "4" },
        // letti dall'intestazione dei dump di mysqldump e dagli strumenti (P3.13): SET @OLD_SQL_NOTES=@@SQL_NOTES, ...
        { "sql_notes", "1" }, { "sql_log_bin", "1" }, { "sql_quote_show_create", "1" }, { "sql_warnings", "0" },
        { "gtid_mode", "OFF" }, { "gtid_executed", "" }, { "gtid_purged", "" }, { "enforce_gtid_consistency", "OFF" }, { "log_bin", "0" }, { "net_read_timeout", "30" },
        // P4.4 fase 1: il binlog non c'è, ma gli strumenti leggono queste variabili prima di partire (mysqldump,
        // canali di replica, Debezium). Valori di un MySQL 8 con log_bin = OFF; server_id come MariaDB (1).
        { "server_id", "1" }, { "server_uuid", "" }, { "binlog_format", "ROW" }, { "log_bin_basename", "" }, { "log_bin_index", "" },
        { "log_bin_trust_function_creators", "0" }, { "binlog_expire_logs_seconds", "2592000" },
        { "max_binlog_size", "1073741824" }, { "sync_binlog", "1" }, { "binlog_checksum", "CRC32" },
        { "log_replica_updates", "ON" }, { "log_slave_updates", "ON" },
        { "net_write_timeout", "60" }, { "information_schema_stats_expiry", "86400" }, { "innodb_lock_wait_timeout", "50" },
        { "local_infile", "ON" },
        // lette da Connector/J all'apertura insieme a @@transaction_isolation: senza, la connessione fallisce con
        // "Unknown system variable" (stessi valori della risposta rapida di mysql_wire.c)
        { "init_connect", "" }, { "character_set_system", "utf8mb3" }, { "net_buffer_length", "16384" },
        { "query_cache_size", "0" }, { "query_cache_type", "OFF" }, { "performance_schema", "0" },
        { "tx_read_only", "0" }, { "innodb_version", "" },
        { NULL, NULL },
};
// sql_mode che descrive i controlli che il motore fa davvero (P4.5; prima ''): errori sui valori fuori tipo
// (STRICT_TRANS_TABLES: tutte le tabelle sono transazionali), mese o giorno 0 rifiutati ma '0000-00-00' accettato
// (NO_ZERO_IN_DATE senza NO_ZERO_DATE), divisione per zero = NULL, GROUP BY permissivo. Fuori dal protocollo
// MySQL || concatena (PIPES_AS_CONCAT). SET sql_mode cambia il valore della sessione; senza una modalità strict
// (STRICT_TRANS_TABLES, STRICT_ALL_TABLES, TRADITIONAL) INSERT e UPDATE correggono i valori invece di fallire
bool executor_mysql_mode(void);
static _Thread_local char g_sql_mode[256];
static _Thread_local bool g_sql_mode_set;
const char* sql_mode_value(void) {
    if (g_sql_mode_set) return g_sql_mode;
    return executor_mysql_mode() ? "STRICT_TRANS_TABLES,NO_ZERO_IN_DATE" : "PIPES_AS_CONCAT,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE";
}
bool sql_mode_strict(void) {
    if (!g_sql_mode_set) return true;
    return strstr(g_sql_mode, "STRICT_TRANS_TABLES") || strstr(g_sql_mode, "STRICT_ALL_TABLES") || strstr(g_sql_mode, "TRADITIONAL");
}
// SET sql_mode = v (NULL = DEFAULT): elementi in maiuscolo, senza spazi e senza elementi vuoti, come li mostra MySQL
void sql_mode_set(const char* v) {
    if (!v) { g_sql_mode_set = false; g_sql_mode[0] = '\0'; return; }
    size_t k = 0;
    for (const char* p = v; *p; ) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        const char* b = p;
        while (*p && *p != ',') p++;
        const char* e = p;
        while (e > b && isspace((unsigned char)e[-1])) e--;
        if (e == b) continue;
        if (k && k + 1 < sizeof(g_sql_mode)) g_sql_mode[k++] = ',';
        for (; b < e && k + 1 < sizeof(g_sql_mode); b++) g_sql_mode[k++] = (char)toupper((unsigned char)*b);
    }
    g_sql_mode[k] = '\0';
    g_sql_mode_set = true;
}
static const char* sysvar_value(const char* name) {
    // P4.5: contatori dell'ultimo statement, non valori fissi
    static _Thread_local char wc[24];
    if (!strcasecmp(name, "warning_count")) { snprintf(wc, sizeof wc, "%d", executor_warning_count()); return wc; }
    if (!strcasecmp(name, "error_count")) return "0";
    for (size_t i = 0; SYSVARS[i][0]; i++) if (!strcasecmp(SYSVARS[i][0], name)) return SYSVARS[i][1];
    return NULL;
}

// operandi e risultati delle operazioni bit a bit: interi a 64 bit senza segno, come MySQL
static uint64_t bit_operand(const EvalVal* v) {
    if (v->is_int) return (uint64_t)v->inum;
    double d = ev_as_num(v);
    if (d < 0) return (uint64_t)(int64_t)llround(d);
    return d >= 18446744073709551615.0 ? UINT64_MAX : (uint64_t)llround(d);
}
void ev_unsigned(EvalCtx* c, EvalVal* out, uint64_t r) {
    if (r <= (uint64_t)INT64_MAX) { ev_int(out, (int64_t)r); out->is_unsigned = true; return; }
    char b[24];
    snprintf(b, sizeof(b), "%llu", (unsigned long long)r);
    ev_set_text(c, out, b, strlen(b));
    out->is_num = true;
    out->is_dec = true;                 // intero senza segno oltre 2^63: esatto come decimale
    out->is_unsigned = true;
    out->num = (double)r;
}

// + - * con almeno un operando UNSIGNED: il risultato è UNSIGNED e deve stare in [0, 2^64-1], altrimenti MySQL dà
// l'errore 1690 "BIGINT UNSIGNED value is out of range" (CR-B10). false = operandi non interi, non applicabile
static bool uint_arith(EvalCtx* c, EvalVal* out, OpType op, const EvalVal* a, const EvalVal* b) {
    Dec x, y, r;
    if (!ev_get_dec(a, &x) || !ev_get_dec(b, &y)) return false;
    bool ok = op == OP_PLUS ? dec_add(&x, &y, &r) : op == OP_MINUS ? dec_sub(&x, &y, &r) : dec_mul(&x, &y, &r);
    uint64_t u;
    if (ok && dec_to_u64(&r, &u)) { ev_unsigned(c, out, u); return true; }
    ctx_error(c, "BIGINT UNSIGNED value is out of range in '%s'", op == OP_PLUS ? "+" : op == OP_MINUS ? "-" : "*");
    ev_null(out);
    return true;
}

// operatori di MySQL e variabili, scritti dal parser come funzioni interne "__..."
// collation esplicita di un operando (x COLLATE nome, BINARY x): 1 = distingue maiuscole e minuscole (binary, _bin,
// _cs), 2 = no (_ci), 0 = nessuna. Come in MySQL prevale su quella della colonna
static int coll_kind(const ASTExpr* x) {
    if (!x || x->type != EXPR_FUNC || strcmp(x->func, "__COLLATE") || x->nargs != 2 || !x->args[1]->str_val) return 0;
    const char* n = x->args[1]->str_val;
    size_t l = strlen(n);
    if (l >= 3 && !strcasecmp(n + l - 3, "_ci")) return 2;
    return 1;
}

bool tnorm_text(const char* sv, int kind, char* buf, size_t n);
static bool eval_internal(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    if (f[0] != '_' || f[1] != '_') return false;
    if (FIS("__DEFAULT")) { ev_null(out); return true; }   // DEFAULT fuori da VALUES / SET col = DEFAULT
    if (FIS("__TNORM")) {                                  // testo di una data nella forma di un DATE (1) / DATETIME (2)
        eval_expr(e->args[0], c, out);
        if (out->null || out->is_num) return true;
        char buf[40];
        const char* sv = ev_s(out);
        if (tnorm_text(sv, (int)e->args[1]->int_val, buf, sizeof(buf)) && strcmp(buf, sv)) ev_set_text(c, out, buf, strlen(buf));
        return true;
    }
    if (FIS("__UVAR"))   { uservar_get(e->args[0]->str_val, out); return true; }
    if (FIS("__SYSVAR")) {
        const char* vn = e->args[0]->str_val;
        bool glob = !strncasecmp(vn, "global.", 7);      // @@global.x (il lexer toglie session. e local.)
        if (glob) vn += 7;
        if (!strcasecmp(vn, "foreign_key_checks")) { ev_int(out, executor_fk_checks()); return true; }
        if (!strcasecmp(vn, "event_scheduler")) {
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false;
            out->str = executor_event_scheduler() ? "ON" : "OFF";
            return true;
        }
        if (!strcasecmp(vn, "cache_size")) { ev_int(out, db_cache_size()); return true; }
        if (!strcasecmp(vn, "log_bin")) { ev_int(out, db_log_bin_on()); return true; }   // P4.4 fase 3
        if (!strcasecmp(vn, "server_uuid")) {
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false;
            out->str = db_server_uuid();
            return true;
        }
        if (!strcasecmp(vn, "wal_archive_max_mb")) { ev_int(out, db_wal_archive_mb()); return true; }
        if (!strcasecmp(vn, "wal_archive")) {
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false;
            out->str = db_wal_archive_on() ? "ON" : "OFF";
            return true;
        }
        if (!strcasecmp(vn, "synchronous")) {
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false; out->str = db_synchronous();
            return true;
        }
        if (!strcasecmp(vn, "transaction_isolation") || !strcasecmp(vn, "tx_isolation")) {   // della sessione o globale (P1.19)
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false; out->str = db_isolation(glob);
            return true;
        }
        if (!strcasecmp(vn, "identity") || !strcasecmp(vn, "last_insert_id")) { ev_int(out, g_last_insert_id); return true; }
        if (!strcasecmp(vn, "sql_mode")) {
            out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false; out->str = sql_mode_value();
            return true;
        }
        const char* v = sysvar_value(vn);
        if (!v) { ctx_error(c, "Unknown system variable '%s'", vn); ev_null(out); return true; }
        double d;
        if (v[0] && text_is_number(v, &d) && strlen(v) < 18) ev_int(out, (int64_t)d);
        else { out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false; out->str = v; }
        return true;
    }
    if (FIS("__UASSIGN")) {
        EvalVal v;
        eval_expr(e->args[1], c, &v);
        uservar_set(e->args[0]->str_val, &v);
        uservar_get(e->args[0]->str_val, out);
        return true;
    }
    EvalVal a, b;
    eval_expr(e->args[0], c, &a);
    if (FIS("__ISTRUE") || FIS("__ISFALSE")) {   // x IS TRUE / IS FALSE: mai NULL
        int t = ev_truth(&a);
        ev_int(out, f[4] == 'T' ? t == 1 : t == 0);
        return true;
    }
    if (FIS("__BITNOT")) { if (a.null) ev_null(out); else ev_unsigned(c, out, ~bit_operand(&a)); return true; }
    if (FIS("__COLLATE")) {                             // x COLLATE nome, BINARY x: il valore, con la collation scelta
        ev_copy(out, &a);
        if (!a.null && !a.is_num) out->ci = coll_kind(e) == 2;
        return true;
    }
    eval_expr(e->args[1], c, &b);
    if (FIS("__NSEQ")) {                                // a <=> b: NULL <=> NULL è vero
        if (a.null || b.null) ev_int(out, a.null && b.null);
        else ev_int(out, ev_cmp(&a, &b) == 0);
        return true;
    }
    if (FIS("__PIPES")) {
        if (executor_mysql_mode()) {                           // MySQL: || è OR
            int x = ev_truth(&a), y = ev_truth(&b);
            if (x == 1 || y == 1) ev_int(out, 1);
            else if (x < 0 || y < 0) ev_null(out);
            else ev_int(out, 0);
            return true;
        }
        if (a.null || b.null) { ev_null(out); return true; }   // standard: concatenazione
        const char* x = ev_s(&a);
        size_t lx = strlen(x);
        char* buf = sv_malloc(lx + strlen(ev_s(&b)) + 1);
        if (!buf) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
        memcpy(buf, x, lx);
        strcpy(buf + lx, ev_s(&b));
        ev_set_text(c, out, buf, strlen(buf));
        free(buf);
        return true;
    }
    if (FIS("__XOR")) {
        int x = ev_truth(&a), y = ev_truth(&b);
        if (x < 0 || y < 0) ev_null(out); else ev_int(out, x != y);
        return true;
    }
    if (a.null || b.null) { ev_null(out); return true; }
    uint64_t x = bit_operand(&a), y = bit_operand(&b), r;
    if (FIS("__BITAND"))      r = x & y;
    else if (FIS("__BITOR"))  r = x | y;
    else if (FIS("__BITXOR")) r = x ^ y;
    else if (FIS("__SHL"))    r = y >= 64 ? 0 : x << y;
    else if (FIS("__SHR"))    r = y >= 64 ? 0 : x >> y;
    else return false;
    ev_unsigned(c, out, r);
    return true;
}


// ── sequenze (CREATE SEQUENCE, NEXTVAL / CURRVAL / SETVAL): come in PostgreSQL non sono transazionali;
//    stato in un file di testo accanto al catalogo, riscritto a ogni cambio ──

// Protezione: solo con il motore in esclusiva; db_execute_readonly rifiuta NEXTVAL / SETVAL.
Seq*  g_seq;
int   g_nseq;
static int g_capseq;
static char  g_seq_path[1100];

// nome nel file: %XX per spazi, controlli, '%' (prima un nome con spazi non si rileggeva più)
static void seq_put_name(FILE* f, const char* n) {
    for (const unsigned char* p = (const unsigned char*)n; *p; p++)
        if (*p <= ' ' || *p == '%' || *p == 0x7f) fprintf(f, "%%%02X", *p); else fputc(*p, f);
}
static void seq_get_name(char* s) {
    char* w = s;
    for (char* r = s; *r; r++) {
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char h[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(h, NULL, 16);
            r += 2;
        } else *w++ = *r;
    }
    *w = '\0';
}

// stato delle sequenze nel file: temporaneo scritto e sincronizzato, poi sostituzione atomica (prima remove + rename
// senza fsync: una caduta in mezzo perdeva il file e le sequenze ripartivano dall'inizio). false = non salvato
static bool seq_save(void) {
    if (!g_seq_path[0]) return true;
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_seq_path);
    FILE* f = sv_fopen_private(tmp, "w");
    if (!f) return false;
    bool ok = true;
    for (int i = 0; i < g_nseq && ok; i++) {
        Seq* q = &g_seq[i];
        seq_put_name(f, q->db);
        fputc(' ', f);
        seq_put_name(f, q->name);
        int64_t v = q->has_res ? q->res : q->value;
        bool called = q->has_res ? true : q->called;
        ok = fprintf(f, " %lld %lld %lld %lld %lld %d %d\n", (long long)v, (long long)q->inc,
                     (long long)q->minv, (long long)q->maxv, (long long)q->start, q->cycle, called) > 0;
    }
    ok = ok && fflush(f) == 0 && sv_fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (!ok || sv_replace_file(tmp, g_seq_path) != 0) { remove(tmp); return false; }
    return true;
}

// chiusura pulita: valori esatti, senza la riserva
void executor_seq_flush(void) {
    bool any = false;
    for (int i = 0; i < g_nseq; i++) if (g_seq[i].has_res) { g_seq[i].has_res = false; any = true; }
    if (any) seq_save();
}

void executor_set_seq_file(const char* path) {
    free(g_seq);
    g_seq = NULL;
    g_nseq = g_capseq = 0;
    sv_strlcpy(g_seq_path, sizeof(g_seq_path), path ? path : "");
    FILE* f = path ? fopen(path, "r" SV_FE) : NULL;
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        Seq q;
        memset(&q, 0, sizeof(q));
        long long v, inc, mn, mx, st;
        int cy, ca;
        if (sscanf(line, "%63s %63s %lld %lld %lld %lld %lld %d %d", q.db, q.name, &v, &inc, &mn, &mx, &st, &cy, &ca) != 9) continue;
        seq_get_name(q.db);
        seq_get_name(q.name);
        q.value = v; q.inc = inc; q.minv = mn; q.maxv = mx; q.start = st; q.cycle = cy; q.called = ca;
        if (g_nseq == g_capseq) {
            int nc = g_capseq ? g_capseq * 2 : 16;
            Seq* nv = sv_realloc(g_seq, sizeof(Seq) * (size_t)nc);
            if (!nv) break;
            g_seq = nv; g_capseq = nc;
        }
        g_seq[g_nseq++] = q;
    }
    fclose(f);
}

static Seq* seq_find(const char* db, const char* name) {
    for (int i = 0; i < g_nseq; i++) if (!strcasecmp(g_seq[i].db, db) && !strcasecmp(g_seq[i].name, name)) return &g_seq[i];
    return NULL;
}

// "s" nel database corrente o "db.s"
static Seq* seq_lookup(ExecCtx* x, const char* ref, char* err, size_t en) {
    char db[SV_MAX_NAME_LEN] = "", name[SV_MAX_NAME_LEN];
    const char* dot = strchr(ref, '.');
    if (dot) { snprintf(db, sizeof(db), "%.*s", (int)(dot - ref) >= (int)sizeof(db) ? (int)sizeof(db) - 1 : (int)(dot - ref), ref); snprintf(name, sizeof(name), "%s", dot + 1); }
    else {
        Database* d = x ? catalog_current_db(x->catalog) : NULL;
        if (!d) { snprintf(err, en, "No database selected"); return NULL; }
        sv_strlcpy(db, sizeof(db), d->name);
        snprintf(name, sizeof(name), "%s", ref);
    }
    Seq* q = seq_find(db, name);
    if (!q) snprintf(err, en, "Sequence '%.64s' does not exist", ref);
    return q;
}

void executor_drop_db_sequences(const char* db) {
    int k = 0;
    for (int i = 0; i < g_nseq; i++) if (strcasecmp(g_seq[i].db, db)) g_seq[k++] = g_seq[i];
    if (k != g_nseq) { g_nseq = k; seq_save(); }
}

static void seq_remember(const Seq* q) {                       // CURRVAL / LASTVAL della sessione
    char key[2 * SV_MAX_NAME_LEN + 8];
    snprintf(key, sizeof(key), "\x01seq.%s.%s", q->db, q->name);
    EvalVal v;
    ev_int(&v, q->value);
    uservar_set(key, &v);
    uservar_set("\x01seq.last", &v);
}

// NEXTVAL / CURRVAL / SETVAL / LASTVAL
static bool eval_sequence(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    if ((!FIS("NEXTVAL")) && (!FIS("CURRVAL")) && (!FIS("SETVAL")) && (!FIS("LASTVAL"))) return false;
    if (g_describe) { ev_null(out); return true; }      // PREPARE: solo la forma del risultato, nessun effetto
    if (FIS("LASTVAL")) {
        uservar_get("\x01seq.last", out);
        if (out->null) ctx_error(c, "%s", "LASTVAL is not yet defined in this session");
        return true;
    }
    EvalVal a;
    eval_expr(e->args[0], c, &a);
    if (a.null) { ev_null(out); return true; }
    char ref[130], err[200];
    snprintf(ref, sizeof(ref), "%.129s", ev_s(&a));
    Seq* q = seq_lookup(c->x, ref, err, sizeof(err));
    if (!q) { ctx_error(c, "%s", err); ev_null(out); return true; }
    if (FIS("CURRVAL")) {
        char key[2 * SV_MAX_NAME_LEN + 8];
        snprintf(key, sizeof(key), "\x01seq.%s.%s", q->db, q->name);
        uservar_get(key, out);
        if (out->null) ctx_error(c, "currval of sequence '%s' is not yet defined in this session", q->name);
        return true;
    }
    if (FIS("SETVAL")) {
        EvalVal v, called;
        eval_expr(e->args[1], c, &v);
        if (e->nargs > 2) eval_expr(e->args[2], c, &called); else ev_int(&called, 1);
        if (v.null) { ev_null(out); return true; }
        int64_t x = (int64_t)ev_as_num(&v);
        if (x < q->minv || x > q->maxv) { ctx_error(c, "setval: value %.40s is out of bounds for the sequence", ev_s(&v)); ev_null(out); return true; }
        q->value = x;
        q->called = ev_truth(&called) == 1;
        q->has_res = false;
        if (!seq_save()) { ctx_error(c, "setval: cannot save the state of sequence '%s' (disk?)", q->name); ev_null(out); return true; }
        if (q->called) seq_remember(q);
        ev_int(out, x);
        return true;
    }
    int64_t next;                                              // NEXTVAL
    if (!q->called) next = q->value;
    else if (__builtin_add_overflow(q->value, q->inc, &next) || next > q->maxv || next < q->minv) {
        if (!q->cycle) { ctx_error(c, "nextval: reached the limit of sequence '%s'", q->name); ev_null(out); return true; }
        next = q->inc > 0 ? q->minv : q->maxv;
    }
    bool wrapped = q->called && q->value != next && (q->inc > 0 ? next < q->value : next > q->value);
    if (!q->has_res || wrapped || (q->inc > 0 ? next > q->res : next < q->res)) {   // riserva finita: un'altra
        Seq keep = *q;
        int64_t res;
        if (__builtin_mul_overflow(q->inc, (int64_t)31, &res) || __builtin_add_overflow(next, res, &res) ||
            res > q->maxv || res < q->minv) res = q->inc > 0 ? q->maxv : q->minv;
        q->value = next;
        q->called = true;
        q->res = res;
        q->has_res = true;
        if (!seq_save()) { *q = keep; ctx_error(c, "nextval: cannot save the state of sequence '%s' (disk?)", q->name); ev_null(out); return true; }
    }
    q->value = next;
    q->called = true;
    seq_remember(q);
    ev_int(out, next);
    return true;
}

QueryResult* exec_sequence(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    char msg[200];
    Seq* q = seq_find(db->name, n->seq.name);
    if (n->seq.op == 1) {                                      // DROP
        if (!q) {
            if (n->if_exists) return result_ok_msg(0);
            snprintf(msg, sizeof(msg), "Sequence '%.64s' does not exist", n->seq.name);
            return result_error_msg(msg);
        }
        *q = g_seq[--g_nseq];
        seq_save();
        return result_ok_msg(0);
    }
    if (n->seq.op == 0) {                                      // CREATE
        if (!sv_name_ok(n->seq.name)) return bad_name_error("sequence");
        if (q) {
            if (n->if_exists) return result_ok_msg(0);
            snprintf(msg, sizeof(msg), "Sequence '%.64s' already exists", n->seq.name);
            return result_error_msg(msg);
        }
        if (catalog_get_table(ctx->catalog, db->name, n->seq.name)) { snprintf(msg, sizeof(msg), "A table named '%.64s' exists", n->seq.name); return result_error_msg(msg); }
        if (g_nseq == g_capseq) {
            int nc = g_capseq ? g_capseq * 2 : 16;
            Seq* nv = sv_realloc(g_seq, sizeof(Seq) * (size_t)nc);
            if (!nv) return result_error_msg("Out of memory");
            g_seq = nv; g_capseq = nc;
        }
        q = &g_seq[g_nseq++];
        memset(q, 0, sizeof(*q));
        sv_strlcpy(q->db, sizeof(q->db), db->name);
        sv_strlcpy(q->name, sizeof(q->name), n->seq.name);
        q->inc = 1;
        q->minv = 1;
        q->maxv = INT64_MAX;
    } else if (!q) {
        snprintf(msg, sizeof(msg), "Sequence '%.64s' does not exist", n->seq.name);
        return result_error_msg(msg);
    }
    Seq old = *q;
    if (n->seq.has_inc) { if (n->seq.inc == 0) { if (n->seq.op == 0) g_nseq--; else *q = old; return result_error_msg("INCREMENT must not be zero"); } q->inc = n->seq.inc; }
    if (n->seq.op == 0 && q->inc < 0) { q->minv = INT64_MIN; q->maxv = -1; }
    if (n->seq.has_min) q->minv = n->seq.minv;
    if (n->seq.has_max) q->maxv = n->seq.maxv;
    if (n->seq.has_cycle) q->cycle = n->seq.cycle;
    if (n->seq.has_start) q->start = n->seq.start;
    else if (n->seq.op == 0) q->start = q->inc > 0 ? q->minv : q->maxv;
    if (n->seq.op == 0) { q->value = q->start; q->called = false; }
    if (n->seq.restart) { q->value = n->seq.has_restart_with ? n->seq.restart_with : q->start; q->called = false; }
    q->has_res = false;                                      // ALTER: la riserva va rifatta con i nuovi limiti
    if (q->minv > q->maxv || q->start < q->minv || q->start > q->maxv) {
        if (n->seq.op == 0) g_nseq--; else *q = old;
        return result_error_msg("START value must be between MINVALUE and MAXVALUE");
    }
    if (!seq_save()) return result_error_msg("Cannot save the sequences (disk?)");
    return result_ok_msg(0);
}

// buffer di testo che cresce (risultati delle funzioni di testo): il buffer comune, limitato a EV_TEXT_MAX

void tb_put(TextBuf* t, const char* s, size_t n) {
    if (!t->max) t->max = EV_TEXT_MAX;
    svsb_put(t, s, n);
}
void tb_result(EvalCtx* c, EvalVal* out, TextBuf* t) {
    if (t->oom) { ctx_error(c, "%s", t->toolong ? "String result longer than 16 MB" : "Out of memory"); ev_null(out); }
    else ev_set_text(c, out, t->p ? t->p : "", t->n);
    svsb_free(t);
}

static void now_text(char* buf, size_t n, bool date_only) {
    time_t t = time(NULL);
    struct tm tmv = {0};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(buf, n, date_only ? "%Y-%m-%d" : "%Y-%m-%d %H:%M:%S", &tmv);
}

// ── ricerca full-text (senza indice: si legge ogni riga) ─────────
// Parole: lettere, cifre, '_' e i caratteri UTF-8 non ASCII; senza distinzione maiuscole/minuscole.
static bool ft_wordch(unsigned char ch) { return isalnum(ch) || ch == '_' || ch >= 0x80; }

// occorrenze della parola w (wl byte, minuscola) nei testi; prefix: anche come inizio di una parola
static int ft_count(const char* const* docs, int nd, const char* w, size_t wl, bool prefix) {
    int n = 0;
    for (int d = 0; d < nd; d++) {
        const unsigned char* p = (const unsigned char*)docs[d];
        while (p && *p) {
            while (*p && !ft_wordch(*p)) p++;
            const unsigned char* b = p;
            while (*p && ft_wordch(*p)) p++;
            size_t l = (size_t)(p - b);
            if (l && (l == wl || (prefix && l > wl))) {
                size_t k = 0;
                while (k < wl && tolower(b[k]) == (unsigned char)w[k]) k++;
                if (k == wl) n++;
            }
        }
    }
    return n;
}

// la frase (minuscola) compare in uno dei testi?
static bool ft_phrase(const char* const* docs, int nd, const char* ph, size_t pl) {
    if (!pl) return false;
    for (int d = 0; d < nd; d++)
        for (const char* p = docs[d]; p && *p; p++) {
            size_t k = 0;
            while (k < pl && p[k] && tolower((unsigned char)p[k]) == (unsigned char)ph[k]) k++;
            if (k == pl) return true;
        }
    return false;
}

// ── rilevanza come InnoDB (P4.3) ──
// TF x IDF^2 per ogni parola della ricerca, IDF = log10(righe / righe con la parola) (log10(1.0001) se è in tutte);
// parole di 3-84 caratteri che non sono fra le parole vuote predefinite di InnoDB. N e le righe per parola vengono
// da una lettura della tabella, una volta per statement (la ricerca senza indice legge comunque tutta la tabella)
static const char* const FT_STOP[] = { "a", "about", "an", "are", "as", "at", "be", "by", "com", "de", "en", "for", "from",
    "how", "i", "in", "is", "it", "la", "of", "on", "or", "that", "the", "this", "to", "was", "what", "when", "where",
    "who", "will", "with", "und", "www" };
#define FT_MAX_TERMS 32
#define FT_MAX_PHRASE 16
typedef struct { char w[256]; size_t wl; bool prefix; long long df; } FtTerm;
typedef struct { char op; bool phrase; char text[256]; size_t tl; int idx[FT_MAX_PHRASE]; int nidx; } FtItem;
typedef struct {
    const ASTExpr* e;
    unsigned gen;
    bool boolean, ready;
    char q[512];
    FtTerm terms[FT_MAX_TERMS];
    int nterms;
    FtItem items[FT_MAX_TERMS];
    int nitems;
    long long n;                                    // righe della tabella (0 = statistiche non disponibili)
} FtQuery;
static _Thread_local FtQuery* g_ftq;          // (M4) allocata alla prima MATCH, liberata a fine statement
void eval_ft_release(void) { free(g_ftq); g_ftq = NULL; }

// parola indicizzabile? (lunghezza in caratteri, parole vuote)
static bool ft_token_ok(const char* w, size_t wl) {
    size_t chars = 0;
    for (size_t i = 0; i < wl; i++) if (((unsigned char)w[i] & 0xC0) != 0x80) chars++;
    if (chars < 3 || chars > 84) return false;
    for (size_t i = 0; i < sizeof(FT_STOP) / sizeof(FT_STOP[0]); i++)
        if (strlen(FT_STOP[i]) == wl && !memcmp(FT_STOP[i], w, wl)) return false;
    return true;
}

static int ft_term(FtQuery* fq, const char* w, size_t wl, bool prefix) {
    for (int i = 0; i < fq->nterms; i++)
        if (fq->terms[i].wl == wl && fq->terms[i].prefix == prefix && !memcmp(fq->terms[i].w, w, wl)) return i;
    if (fq->nterms >= FT_MAX_TERMS || wl >= sizeof(fq->terms[0].w)) return -1;
    FtTerm* t = &fq->terms[fq->nterms];
    memcpy(t->w, w, wl);
    t->w[wl] = '\0';
    t->wl = wl;
    t->prefix = prefix;
    t->df = 0;
    return fq->nterms++;
}

// la ricerca (minuscola in q) in elementi: parole e frasi, con + / - di BOOLEAN MODE
static void ft_parse(FtQuery* fq) {
    char* p = fq->q;
    for (char* c = p; *c; c++) *c = (char)tolower((unsigned char)*c);
    while (*p && fq->nitems < FT_MAX_TERMS) {
        while (*p && !ft_wordch((unsigned char)*p) && *p != '"' && !(fq->boolean && (*p == '+' || *p == '-'))) p++;
        if (!*p) break;
        FtItem* it = &fq->items[fq->nitems];
        memset(it, 0, sizeof(*it));
        if (fq->boolean && (*p == '+' || *p == '-')) { it->op = *p++; while (*p == '~' || *p == '<' || *p == '>') p++; }
        if (*p == '"') {                                // frase: le sue parole contano una per una
            char* b = ++p;
            while (*p && *p != '"') p++;
            it->phrase = true;
            it->tl = (size_t)(p - b) < sizeof(it->text) ? (size_t)(p - b) : sizeof(it->text) - 1;
            memcpy(it->text, b, it->tl);
            if (*p) p++;
            for (char* w = it->text; *w && it->nidx < FT_MAX_PHRASE; ) {
                while (*w && !ft_wordch((unsigned char)*w)) w++;
                char* wb = w;
                while (*w && ft_wordch((unsigned char)*w)) w++;
                int k = w > wb && ft_token_ok(wb, (size_t)(w - wb)) ? ft_term(fq, wb, (size_t)(w - wb), false) : -1;
                if (k >= 0) it->idx[it->nidx++] = k;
            }
            if (it->tl) fq->nitems++;
            continue;
        }
        char* b = p;
        while (*p && ft_wordch((unsigned char)*p)) p++;
        size_t wl = (size_t)(p - b);
        bool prefix = fq->boolean && *p == '*';
        if (prefix) p++;
        if (!wl || (!prefix && !ft_token_ok(b, wl))) continue;   // corta o parola vuota: ignorata, come InnoDB
        int k = ft_term(fq, b, wl, prefix);
        if (k < 0) continue;
        it->idx[0] = k;
        it->nidx = 1;
        fq->nitems++;
    }
}

// in quante righe della tabella compare ogni parola (e quante righe ha): lettura delle colonne della ricerca
static void ft_stats(FtQuery* fq, ASTExpr* e, EvalCtx* c, int nc) {
    fq->n = 0;
    int s = -1, cols[64];
    if (nc > 64 || !c->x || !c->x->bp) return;
    for (int i = 0; i < nc; i++) {
        ASTExpr* a = e->args[i];
        if (a->type != EXPR_COLUMN || a->bound <= 0 || a->outer || a->rt_const) return;
        int si = BOUND_SRC(a->bound);
        if (s >= 0 && si != s) return;
        s = si;
        cols[i] = BOUND_COL(a->bound);
    }
    if (s < 0 || s >= c->nsrc) return;
    Source* S = &c->src[s];
    if (!S->ts || S->is_view || S->lateral || !fq->nterms) return;
    Database* cur = S->db[0] ? NULL : catalog_current_db(c->x->catalog);
    const char* dbn = S->db[0] ? S->db : cur ? cur->name : NULL;
    if (dbn && nc <= SV_MAX_KEY_COLS) {                // con un indice FULLTEXT sulle colonne: righe per parola dall'indice
        bool ok = true;
        long long nd = 0;
        for (int k = 0; ok && k < fq->nterms; k++) {
            RID* r = NULL;
            int n = 0;
            ok = fti_lookup(c->x, dbn, S->ts, cols, nc, fq->terms[k].w, fq->terms[k].wl, fq->terms[k].prefix, &r, &n, &nd);
            fq->terms[k].df = n;
            free(r);
        }
        if (ok) { fq->n = nd; return; }
        for (int k = 0; k < fq->nterms; k++) fq->terms[k].df = 0;
    }
    HeapFile* hf = heap_open(c->x->bp, S->ts->root_page_id, S->ts->num_pages);
    HeapScan* sc = hf ? heap_scan_open(hf, S->ts) : NULL;
    if (!sc) { free(hf); return; }
    bool seen[FT_MAX_TERMS];
    Tuple* t;
    RID rid;
    long long n = 0;
    while ((t = heap_scan_next(sc, &rid)) != NULL) {
        n++;
        memset(seen, 0, sizeof(seen));
        for (int i = 0; i < nc; i++) {
            if (cols[i] >= t->num_values || cols[i] >= S->ts->num_columns) continue;
            EvalVal v;
            ev_from_col(&v, &t->values[cols[i]], &S->ts->columns[cols[i]]);
            if (v.null) continue;
            const unsigned char* p = (const unsigned char*)ev_s(&v);
            while (*p) {
                while (*p && !ft_wordch(*p)) p++;
                const unsigned char* b = p;
                while (*p && ft_wordch(*p)) p++;
                size_t l = (size_t)(p - b);
                for (int k = 0; l && k < fq->nterms; k++) {
                    const FtTerm* ft = &fq->terms[k];
                    if (seen[k] || l < ft->wl || (!ft->prefix && l != ft->wl)) continue;
                    size_t m = 0;
                    while (m < ft->wl && tolower(b[m]) == (unsigned char)ft->w[m]) m++;
                    if (m == ft->wl) seen[k] = true;
                }
            }
        }
        for (int k = 0; k < fq->nterms; k++) if (seen[k]) fq->terms[k].df++;
        tuple_free(t);
    }
    heap_scan_close(sc);
    free(hf);
    fq->n = n;
}

// P4.3: righe candidate di MATCH(colonne) AGAINST(...) dall'indice invertito, in ordine di pagina: le righe con
// punteggio > 0 hanno almeno una parola di un elemento senza '-' (o, se ce ne sono, tutte le parole con '+').
// false = indice non utilizzabile (si legge la tabella)
bool ft_match_rids(ExecCtx* x, const char* db, TableSchema* ts, ASTExpr* e, EvalCtx* c, RID** out, int* nout) {
    int nc = e->nargs - 2, cols[SV_MAX_KEY_COLS];
    if (nc < 1 || nc > SV_MAX_KEY_COLS) return false;
    for (int i = 0; i < nc; i++) cols[i] = BOUND_COL(e->args[i]->bound);
    EvalVal q, m;
    eval_expr(e->args[nc], c, &q);
    eval_expr(e->args[nc + 1], c, &m);
    if (q.null) { *out = NULL; *nout = 0; return true; }       // ricerca NULL: nessuna riga
    FtQuery* fq = sv_try_malloc(sizeof(FtQuery));
    if (!fq) return false;
    memset(fq, 0, sizeof(*fq));
    fq->boolean = m.is_int && m.inum == 1;
    snprintf(fq->q, sizeof(fq->q), "%s", ev_s(&q));
    ft_parse(fq);
    bool req = false;
    for (int i = 0; i < fq->nitems; i++) req |= fq->items[i].op == '+' && !fq->items[i].phrase;
    RidAcc acc = { NULL, 0, 0, false };
    RID* in = NULL;                                             // intersezione delle parole con '+'
    int nin = -1;
    bool ok = true;
    for (int i = 0; ok && i < fq->nitems; i++) {
        const FtItem* it = &fq->items[i];
        if (it->op == '-' || (req && (it->op != '+' || it->phrase))) continue;
        for (int k = 0; ok && k < it->nidx; k++) {
            const FtTerm* t = &fq->terms[it->idx[k]];
            RID* r = NULL;
            int n = 0;
            long long nd;
            if (!(ok = fti_lookup(x, db, ts, cols, nc, t->w, t->wl, t->prefix, &r, &n, &nd))) break;
            if (!req) { ok = !n || rid_acc_cb(&acc, NULL, r, n); free(r); continue; }
            if (nin < 0) { in = r; nin = n; continue; }
            int a = 0, b = 0, w = 0;
            while (a < nin && b < n) {
                int d = fti_ridcmp(&in[a], &r[b]);
                if (!d) { in[w++] = in[a]; b++; }
                if (d <= 0) a++; else b++;
            }
            nin = w;
            free(r);
        }
    }
    free(fq);
    if (!ok) { free(acc.r); free(in); return false; }
    if (req) { *out = in; *nout = nin < 0 ? 0 : nin; return true; }
    if (acc.n > 1) {
        qsort(acc.r, (size_t)acc.n, sizeof(RID), fti_ridcmp);
        int w = 1;
        for (int i = 1; i < acc.n; i++) if (fti_ridcmp(&acc.r[i], &acc.r[w - 1])) acc.r[w++] = acc.r[i];
        acc.n = w;
    }
    *out = acc.r;
    *nout = acc.n;
    return true;
}

static double ft_idf2(const FtQuery* fq, int k) {
    if (fq->n <= 0) return 1;                           // senza statistiche: conta solo la frequenza nella riga
    long long df = fq->terms[k].df;
    if (df <= 0) return 0;
    double idf = df >= fq->n ? log10(1.0001) : log10((double)fq->n / (double)df);
    return idf * idf;
}

// rilevanza di una riga (docs = testi delle colonne della ricerca)
static double ft_rank(const FtQuery* fq, const char* const* docs, int nd) {
    double score = 0;
    bool any_req = false, matched = false;
    for (int i = 0; i < fq->nitems; i++) {
        const FtItem* it = &fq->items[i];
        double part = 0;
        bool hit;
        if (it->phrase) {
            hit = ft_phrase(docs, nd, it->text, it->tl);
            for (int k = 0; hit && k < it->nidx; k++) {
                const FtTerm* t = &fq->terms[it->idx[k]];
                part += ft_count(docs, nd, t->w, t->wl, false) * ft_idf2(fq, it->idx[k]);
            }
        } else {
            const FtTerm* t = &fq->terms[it->idx[0]];
            int tf = ft_count(docs, nd, t->w, t->wl, t->prefix);
            hit = tf > 0;
            part = tf * ft_idf2(fq, it->idx[0]);
        }
        if (it->op == '-') { if (hit) return 0; continue; }
        if (it->op == '+') { any_req = true; if (!hit) return 0; }
        if (hit) { matched = true; score += part; }
    }
    (void)any_req;
    return matched ? score : 0;
}

// ultimo AUTO_INCREMENT generato da questo thread (LAST_INSERT_ID(); una connessione MySQL è un thread)


// ═════════════════════════════════════════════════════════════════
//  Funzioni di MySQL (stringhe, numeri, date, informazioni)
// ═════════════════════════════════════════════════════════════════

_Thread_local long long g_found_rows;
_Thread_local long long g_select_total;    // righe dell'ultima query prima di OFFSET / LIMIT     // FOUND_ROWS(): righe dell'ultima SELECT (senza LIMIT con SQL_CALC_FOUND_ROWS)
_Thread_local long long g_row_count = -1; // ROW_COUNT(): righe modificate dall'ultimo statement

// ── avvisi dell'ultimo statement (P4.5) ─────────────────────────
// Due elenchi: quello che SHOW WARNINGS e @@warning_count leggono (g_warn), e quello dello statement in corso
// (g_new). A fine statement i nuovi avvisi sostituiscono i vecchi; uno statement senza avvisi li azzera, ma solo
// dopo essere stato eseguito: SELECT @@warning_count legge ancora quelli dello statement precedente, come MySQL.
static _Thread_local ExecWarning g_warn[SV_MAX_WARNINGS];
static _Thread_local int g_nwarn, g_warn_total;
static _Thread_local ExecWarning g_new_warn[SV_MAX_WARNINGS];
static _Thread_local int g_nnew, g_new_total;
// P4.6: LOAD DATA inserisce una riga alla volta; gli avvisi devono dire la riga del file, non "row 1"
static _Thread_local int g_warn_row_base;
void executor_warning_row_base(int base) { g_warn_row_base = base; }
int executor_warning_row(int row) { return row + g_warn_row_base; }

void executor_warning(int code, const char* fmt, ...) {
    g_new_total++;
    if (g_nnew >= SV_MAX_WARNINGS) return;
    ExecWarning* w = &g_new_warn[g_nnew++];
    w->code = code;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(w->message, sizeof(w->message), fmt, ap);
    va_end(ap);
}
void executor_warnings_clear(void) {
    g_nwarn = g_warn_total = g_nnew = g_new_total = 0;
}
int executor_warning_count(void) { return g_warn_total; }
static _Thread_local int g_last_warn;
int executor_last_warning_count(void) { return g_last_warn; }
const ExecWarning* executor_warnings(int* n) { if (n) *n = g_nwarn; return g_warn; }
void executor_warnings_finish(void) {
    if (g_new_total) {
        g_nwarn = g_nnew;
        g_warn_total = g_new_total;
        memcpy(g_warn, g_new_warn, sizeof(ExecWarning) * (size_t)g_nnew);
    } else g_nwarn = g_warn_total = 0;
    g_nnew = g_new_total = 0;
    g_last_warn = g_warn_total;
}
ExecNamedLockHook g_nlock_hook;                  // impostato una volta da db_init
void executor_set_named_lock_hook(ExecNamedLockHook h) { g_nlock_hook = h; }
_Thread_local int g_nl_preset = NL_NONE;
void executor_named_lock_preset(int r) { g_nl_preset = r; }

static _Thread_local bool g_no_triggers;
void executor_set_no_triggers(bool on) { g_no_triggers = on; }
bool executor_no_triggers(void) { return g_no_triggers; }

void executor_session_state(ExecSessionState* out) {
    out->no_triggers = g_no_triggers;
    out->last_insert_id = g_last_insert_id;
    out->found_rows = g_found_rows;
    out->row_count = g_row_count;
    memcpy(out->sql_mode, g_sql_mode, sizeof(out->sql_mode));
    out->sql_mode_set = g_sql_mode_set;
    out->nwarnings = g_nwarn;
    out->warnings_total = g_warn_total;
    memcpy(out->warnings, g_warn, sizeof(ExecWarning) * (size_t)g_nwarn);
}
void executor_set_session_state(const ExecSessionState* in) {
    g_last_insert_id = in->last_insert_id;
    g_found_rows = in->found_rows;
    g_row_count = in->row_count;
    memcpy(g_sql_mode, in->sql_mode, sizeof(g_sql_mode));
    g_sql_mode[sizeof(g_sql_mode) - 1] = '\0';
    g_sql_mode_set = in->sql_mode_set;
    g_no_triggers = in->no_triggers;
    g_nwarn = in->nwarnings > SV_MAX_WARNINGS ? SV_MAX_WARNINGS : in->nwarnings;
    g_warn_total = in->warnings_total;
    memcpy(g_warn, in->warnings, sizeof(ExecWarning) * (size_t)g_nwarn);
    g_nnew = g_new_total = 0;
}

// ── valutazione ──
// true se f è una funzione di questo blocco (e out è il risultato)
// una ricerca si è fermata al limite di passi: errore dello statement, come ER_REGEXP_TIME_OUT di MySQL, invece di
// un "nessuna corrispondenza" falso ripetuto per ogni riga
static bool regex_limit_error(EvalCtx* c, EvalVal* out) {
    if (!sv_regex_take_limit()) return false;
    const char* why = sv_thread_cancelled() ? "Query cancelled"
                    : "Regular expression too expensive for this value (backtracking limit): simplify the pattern";
    if (!sv_thread_cancelled()) sv_scan_abort(why);    // le righe restanti non cambierebbero l'esito
    ctx_error(c, "%s", why);
    ev_null(out);
    return true;
}

static bool eval_mysql_vals(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
static bool eval_mysql(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    // senza argomenti
    if (FIS("FOUND_ROWS")) { ev_int(out, g_found_rows); return true; }
    if (FIS("ROW_COUNT")) { ev_int(out, g_row_count); return true; }
    if (FIS("CONNECTION_ID")) { ev_int(out, (int64_t)(((uintptr_t)&g_found_rows) >> 4) & 0x7fffffff); return true; }
    if (FIS("USER") || FIS("CURRENT_USER") || FIS("SESSION_USER") || FIS("SYSTEM_USER")) {
        ev_set_text(c, out, "root@localhost", 14);
        return true;
    }
    if (FIS("PI")) { ev_num(out, 3.141592653589793); return true; }
    if (FIS("RAND") && e->nargs == 0) { ev_num(out, (double)rand() / ((double)RAND_MAX + 1.0)); return true; }
    if (FIS("UUID")) {
        char b[40];
        unsigned r[8];
        for (int i = 0; i < 8; i++) r[i] = (unsigned)rand() & 0xffff;
        snprintf(b, sizeof(b), "%04x%04x-%04x-%04x-%04x-%04x%04x%04x", r[0], r[1], r[2], (r[3] & 0x0fff) | 0x1000, (r[4] & 0x3fff) | 0x8000, r[5], r[6], r[7]);
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("UUID_SHORT")) { ev_int(out, ((int64_t)time(NULL) << 24) | (rand() & 0xffffff)); return true; }
    if (FIS("RELEASE_ALL_LOCKS")) { ev_int(out, g_nlock_hook ? g_nlock_hook(4, "") : 0); return true; }
    if (FIS("UTC_TIMESTAMP") || FIS("UTC_DATE") || FIS("UTC_TIME") || FIS("SYSDATE") ||
        FIS("LOCALTIME") || FIS("LOCALTIMESTAMP") || FIS("CURTIME") || FIS("CURRENT_TIME")) {
        MyDT t;
        local_now(&t, !strncmp(f, "UTC_", 4));
        char b[32];
        if (FIS("UTC_DATE")) mydt_text(&t, false, b, sizeof(b));
        else if (FIS("UTC_TIME") || FIS("CURTIME") || FIS("CURRENT_TIME")) snprintf(b, sizeof(b), "%02d:%02d:%02d", t.h, t.mi, t.s);
        else mydt_text(&t, true, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("UNIX_TIMESTAMP") && e->nargs == 0) { ev_int(out, (int64_t)time(NULL)); return true; }

    // funzioni con argomenti (valutati qui): g_my_funcs di eval_mysql.c, poi la catena di eval_mysql_vals
    if (e->fmine == 0) {                                   // dipende solo dal nome: calcolato una volta per nodo
        int k = -1;
        for (int i = 0; i < g_my_nfuncs && k < 0; i++) if (!strcmp(f, g_my_funcs[i].name)) k = i;
        e->fmine = (int16_t)(k >= 0 ? k + 1 : -1);
    }
    if (e->fmine < 0) return false;

    // DATE_ADD(d, INTERVAL n unità): l'INTERVAL non è un valore, si legge qui
    if ((FIS("DATE_ADD") || FIS("DATE_SUB") || FIS("ADDDATE") || FIS("SUBDATE")) && e->nargs == 2) {
        int sign = (FIS("DATE_SUB") || FIS("SUBDATE")) ? -1 : 1;
        EvalVal dv, iv;
        eval_expr(e->args[0], c, &dv);
        ASTExpr* ie = e->args[1];
        bool interval = ie->type == EXPR_FUNC && !strcmp(ie->func, "__INTERVAL");
        eval_expr(interval ? ie->args[0] : ie, c, &iv);
        if (dv.null || iv.null) { ev_null(out); return true; }
        MyDT t;
        if (!mydt_parse(ev_s(&dv), &t) || !t.has_date) { ev_null(out); return true; }
        const char* unit = interval && ie->args[1]->str_val ? ie->args[1]->str_val : "DAY";   // ADDDATE(d, n): giorni
        char amt[64], b2[40];
        snprintf(amt, sizeof(amt), "%.63s", ev_s(&iv));
        bool date_only = !t.has_time && (!strcmp(unit, "DAY") || !strcmp(unit, "WEEK") || !strcmp(unit, "MONTH") ||
                                         !strcmp(unit, "QUARTER") || !strcmp(unit, "YEAR") || !strcmp(unit, "YEAR_MONTH"));
        if (!mydt_add(&t, unit, amt, sign)) { ev_null(out); return true; }
        mydt_text(&t, !date_only, b2, sizeof(b2));
        ev_set_text(c, out, b2, strlen(b2));
        return true;
    }

    // i valori degli argomenti: sullo stack fino a 32, oltre sul heap (P3.12: FIELD(ID, ...40 id...) di WordPress;
    // prima gli argomenti dopo il 32° si ignoravano)
    if (e->nargs <= 32) {
        EvalVal a[32];
        return eval_mysql_vals(e, c, out, a, e->nargs);
    }
    EvalVal* a = sv_malloc(sizeof(EvalVal) * (size_t)e->nargs);
    if (!a) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
    bool r = eval_mysql_vals(e, c, out, a, e->nargs);
    free(a);
    return r;
}

// eval_mysql con lo spazio per i valori degli argomenti (na = e->nargs)
static bool eval_mysql_vals(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    const size_t flen = strlen(f);
    // ELT, FIELD, GREATEST, LEAST, ISNULL, CHAR, CONCAT-like: i NULL hanno regole proprie
    bool null_ok = FIS("FIELD") || FIS("ELT") || FIS("ISNULL") || FIS("CHAR") || FIS("VALUES") ||
                   FIS("ANY_VALUE") || FIS("LAST_INSERT_ID") || FIS("QUOTE") || FIS("CAST") ||
                   FIS("NAME_CONST") || FIS("COERCIBILITY") || FIS("BENCHMARK");
    for (int i = 0; i < na; i++) {
        eval_expr(e->args[i], c, &a[i]);
        if (a[i].null && !null_ok) { ev_null(out); return true; }
    }
    #define S(i) ev_s(&a[i])
    #define N(i) ev_as_num(&a[i])
    #define I(i) ((long long)ev_as_num(&a[i]))
    MyFuncEval fn = g_my_funcs[e->fmine - 1].eval;     // una funzione per nome (eval_mysql.c, CR-M2)
    if (fn) { ev_null(out); return fn(e, c, out, a, na); }   // (chi segnala un errore lascia NULL, non un valore a caso)
    char b[128];
    TextBuf tb = {0};

    if (!strncmp(f, "REGEXP_", 7)) {
        bool icase = true;
        int mode_arg = FIS("REGEXP_LIKE") ? 2 : FIS("REGEXP_REPLACE") ? 5 : FIS("REGEXP_SUBSTR") ? 4 : 5;
        if (na > mode_arg && strchr(S(mode_arg), 'c')) icase = false;
        char err[160];
        bool owned;
        SvRegex* re = sv_regex_cached(S(1), icase, err, sizeof(err), &owned);   // pattern costante: compilato una volta
        if (!re) { ctx_error(c, "%s", err); ev_null(out); return true; }
        const char* s = S(0);
        sv_regex_take_limit();
        if (FIS("REGEXP_LIKE")) {
            bool m = sv_regex_match(re, s);
            if (owned) sv_regex_free(re);
            if (regex_limit_error(c, out)) return true;
            ev_int(out, m ? 1 : 0);
            return true;
        }
        long long pos = na > 2 && (!FIS("REGEXP_REPLACE")) ? I(2) : (na > 3 && FIS("REGEXP_REPLACE") ? I(3) : 1);
        long long occ = FIS("REGEXP_REPLACE") ? (na > 4 ? I(4) : 0) : (na > 3 ? I(3) : 1);
        if (pos < 1) pos = 1;
        size_t from = (size_t)(utf8_at(s, (int)(pos - 1)) - s);
        size_t st, en;
        if (FIS("REGEXP_REPLACE")) {                     // tutte (occ = 0) o la n-esima occorrenza
            const char* rep = S(2);
            tb_put(&tb, s, from);
            size_t at = from;
            long long k = 0;
            while (at <= strlen(s) && sv_regex_search(re, s, at, &st, &en)) {
                k++;
                tb_put(&tb, s + at, st - at);
                if (occ == 0 || k == occ) tb_put(&tb, rep, strlen(rep)); else tb_put(&tb, s + st, en - st);
                if (en == st) { if (s[en]) tb_put(&tb, s + en, 1); at = en + 1; } else at = en;
                if (occ && k == occ) break;
            }
            if (at < strlen(s)) tb_put(&tb, s + at, strlen(s) - at);
            if (owned) sv_regex_free(re);
            if (regex_limit_error(c, out)) { free(tb.p); return true; }
            tb_result(c, out, &tb);
            return true;
        }
        size_t at = from;
        bool found = false;
        for (long long k = 0; k < (occ < 1 ? 1 : occ); k++) {
            found = sv_regex_search(re, s, at, &st, &en);
            if (!found) break;
            at = en > st ? en : en + 1;
        }
        if (owned) sv_regex_free(re);
        if (regex_limit_error(c, out)) return true;
        if (FIS("REGEXP_SUBSTR")) { if (found) ev_set_text(c, out, s + st, en - st); else ev_null(out); return true; }
        if (!found) { ev_int(out, 0); return true; }
        int p1 = 1;
        for (size_t i = 0; i < st; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) p1++;
        ev_int(out, p1);
        return true;
    }
    {
        static const struct { const char* n; int k; } MATH[] = {
            { "EXP", 1 }, { "LN", 2 }, { "LOG10", 3 }, { "LOG2", 4 }, { "RADIANS", 5 }, { "DEGREES", 6 }, { "SIN", 7 }, { "COS", 8 },
            { "TAN", 9 }, { "COT", 10 }, { "ASIN", 11 }, { "ACOS", 12 } };
        for (size_t i = 0; i < sizeof(MATH) / sizeof(MATH[0]); i++)
            if (!strcmp(f, MATH[i].n)) {
                double x = N(0), r = 0;
                switch (MATH[i].k) {
                    case 1: r = exp(x); if (r - r != 0) { ctx_error(c, "%s", "DOUBLE value is out of range in 'exp'"); ev_null(out); return true; } break;
                    case 2: if (x <= 0) { ev_null(out); return true; } r = log(x); break;
                    case 3: if (x <= 0) { ev_null(out); return true; } r = log10(x); break;
                    case 4: if (x <= 0) { ev_null(out); return true; } r = log2(x); break;
                    case 5: r = x * 3.141592653589793 / 180; break;
                    case 6: r = x * 180 / 3.141592653589793; break;
                    case 7: r = sin(x); break;
                    case 8: r = cos(x); break;
                    case 9: r = tan(x); break;
                    case 10: r = 1 / tan(x); break;
                    case 11: if (x < -1 || x > 1) { ev_null(out); return true; } r = asin(x); break;
                    case 12: if (x < -1 || x > 1) { ev_null(out); return true; } r = acos(x); break;
                }
                ev_num(out, r);
                return true;
            }
    }
    // parti di una data
    MyDT t;
    if (!mydt_parse(S(f[0] == 'E' && FIS("EXTRACT") ? 1 : 0), &t)) { ev_null(out); return true; }
    if (FIS("DATE")) { if (!t.has_date) { ev_null(out); return true; } mydt_text(&t, false, b, sizeof(b)); ev_set_text(c, out, b, strlen(b)); return true; }
    if (FIS("TIME")) { snprintf(b, sizeof(b), "%02d:%02d:%02d", t.h, t.mi, t.s); ev_set_text(c, out, b, strlen(b)); return true; }
    if (FIS("HOUR")) { ev_int(out, t.h); return true; }
    if (FIS("MINUTE")) { ev_int(out, t.mi); return true; }
    if (FIS("SECOND")) { ev_int(out, t.s); return true; }
    if (FIS("MICROSECOND")) { ev_int(out, t.us); return true; }
    if (!t.has_date) { ev_null(out); return true; }
    if (FIS("DAYOFWEEK")) { ev_int(out, (weekday_mon0(&t) + 1) % 7 + 1); return true; }
    if (FIS("WEEKDAY")) { ev_int(out, weekday_mon0(&t)); return true; }
    if (FIS("DAYOFMONTH")) { ev_int(out, t.d); return true; }
    if (FIS("DAYOFYEAR")) { ev_int(out, day_of_year(&t)); return true; }
    if (FIS("WEEK")) { ev_int(out, mysql_week(&t, na > 1 ? (int)I(1) & 7 : 0, NULL)); return true; }
    if (FIS("WEEKOFYEAR")) { ev_int(out, mysql_week(&t, 3, NULL)); return true; }
    if (FIS("YEARWEEK")) { int yy; int w = mysql_week(&t, na > 1 ? ((int)I(1) & 7) | 2 : 2, &yy); ev_int(out, yy * 100 + w); return true; }
    if (FIS("QUARTER")) { ev_int(out, (t.mo + 2) / 3); return true; }
    if (FIS("MONTHNAME")) { const char* m = t.mo >= 1 && t.mo <= 12 ? MONTH_NAMES[t.mo - 1] : ""; ev_set_text(c, out, m, strlen(m)); return true; }
    if (FIS("DAYNAME")) { const char* d = DAY_NAMES[weekday_mon0(&t)]; ev_set_text(c, out, d, strlen(d)); return true; }
    if (FIS("LAST_DAY")) { t.d = days_in_month(t.y, t.mo); mydt_text(&t, false, b, sizeof(b)); ev_set_text(c, out, b, strlen(b)); return true; }
    if (FIS("TO_DAYS")) { ev_int(out, days_from_civil(t.y, t.mo, t.d) + 719528); return true; }
    if (FIS("TO_SECONDS")) { ev_int(out, (days_from_civil(t.y, t.mo, t.d) + 719528) * 86400LL + t.h * 3600 + t.mi * 60 + t.s); return true; }
    if (FIS("DATE_FORMAT") || FIS("TIME_FORMAT")) { date_format_into(&t, S(1), &tb); tb_result(c, out, &tb); return true; }
    if (FIS("EXTRACT")) {
        const char* u = S(0);
        long long v = !strcmp(u, "YEAR") ? t.y : !strcmp(u, "MONTH") ? t.mo : !strcmp(u, "DAY") ? t.d : !strcmp(u, "HOUR") ? t.h :
                      !strcmp(u, "MINUTE") ? t.mi : !strcmp(u, "SECOND") ? t.s : !strcmp(u, "MICROSECOND") ? t.us :
                      !strcmp(u, "QUARTER") ? (t.mo + 2) / 3 : !strcmp(u, "WEEK") ? mysql_week(&t, 0, NULL) :
                      !strcmp(u, "YEAR_MONTH") ? t.y * 100LL + t.mo : !strcmp(u, "DAY_HOUR") ? t.d * 100LL + t.h :
                      !strcmp(u, "HOUR_MINUTE") ? t.h * 100LL + t.mi : !strcmp(u, "DAY_MINUTE") ? (t.d * 100LL + t.h) * 100 + t.mi :
                      !strcmp(u, "MINUTE_SECOND") ? t.mi * 100LL + t.s : !strcmp(u, "HOUR_SECOND") ? (t.h * 100LL + t.mi) * 100 + t.s : -1;
        if (v < 0) { ctx_error(c, "Unknown unit %s in EXTRACT", u); ev_null(out); return true; }
        ev_int(out, v);
        return true;
    }
    #undef S
    #undef N
    #undef I
    free(tb.p);
    return false;
}

// GROUP_CONCAT: argomenti = valori, chiavi di ORDER BY, separatore; col_name = "#gc nv no flags". Sulle righe del
// gruppo con lo stesso accumulatore della scansione che aggrega (agg_acc_row): un'unica regola per le due strade
static void agg_acc_final(AggAcc* a, const ASTExpr* e, EvalCtx* c, EvalVal* out);
static void eval_group_concat(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    Tuple** saved = c->cur;
    AggAcc acc;
    agg_acc_init(&acc, e);
    bool ok = true;
    for (int k = 0; k < c->ngrp && ok && !sv_yield_cancelled(c->may_yield); k++) {
        c->cur = c->grp[k];
        ok = agg_acc_row(&acc, e, c);
    }
    c->cur = saved;
    if (!ok) { agg_acc_free(&acc); ev_null(out); return; }
    agg_acc_final(&acc, e, c, out);
    if (!out->null) {                                            // il testo è dell'accumulatore: al risultato
        TextBuf res = acc.gc;
        memset(&acc.gc, 0, sizeof(acc.gc));
        tb_result(c, out, &res);
    }
    agg_acc_free(&acc);
}

// valore SQL come testo JSON: numeri così come sono, NULL -> null, oggetti / array JSON così come sono, testo tra virgolette
static char* json_of(const EvalVal* v) {
    if (v->null) return sv_strdup("null");
    const char* s = ev_s(v);
    if (v->is_num) return sv_strdup(s);
    if ((*s == '{' || *s == '[') && sj_valid(s)) return sv_strdup(s);
    return sj_quote(s);
}

static bool em_json_modify(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen) {
    EvalVal d;
    eval_expr(e->args[0], c, &d);
    if (d.null) { ev_null(out); return true; }
    char* doc = sv_strdup(ev_s(&d));
    int op = FIS("JSON_SET") ? 0 : FIS("JSON_INSERT") ? 1 : FIS("JSON_REPLACE") ? 2 : FIS("JSON_REMOVE") ? 3 :
             FIS("JSON_ARRAY_APPEND") ? 4 : 5;
    int step = op == 3 ? 1 : 2;
    if (op != 3 && e->nargs % 2 == 0) { free(doc); ctx_error(c, "Wrong number of arguments for %s", f); ev_null(out); return true; }
    for (int i = 1; doc && i < e->nargs; i += step) {
        EvalVal pv, vv;
        eval_expr(e->args[i], c, &pv);
        if (pv.null) { free(doc); doc = NULL; break; }
        char* val = NULL;
        if (op != 3) { eval_expr(e->args[i + 1], c, &vv); val = json_of(&vv); }
        char* nd = sj_modify(doc, ev_s(&pv), val ? val : "", op);
        free(val);
        free(doc);
        doc = nd;
        if (!doc) { ctx_error(c, "Invalid JSON document or path in %s", f); ev_null(out); return true; }
    }
    if (!doc) { ev_null(out); return true; }
    char* nd = sj_normalize(doc, strlen(doc));
    free(doc);
    if (!nd) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
    ev_set_text(c, out, nd, strlen(nd));
    free(nd);
    return true;
}

static bool em_json(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen) {
    bool known = FIS("JSON_KEYS") || FIS("JSON_CONTAINS") || FIS("JSON_CONTAINS_PATH") || FIS("JSON_SEARCH") ||
                 FIS("JSON_PRETTY") || FIS("JSON_DEPTH") || FIS("JSON_MERGE_PATCH") || FIS("JSON_QUOTE") ||
                 FIS("JSON_STORAGE_SIZE") || FIS("JSON_MERGE_PRESERVE") || FIS("JSON_MERGE");
    if (!known) return false;
    EvalVal d;
    eval_expr(e->args[0], c, &d);
    if (FIS("JSON_QUOTE")) {
        if (d.null) { ev_null(out); return true; }
        char* q = sj_quote(ev_s(&d));
        if (q) { ev_set_text(c, out, q, strlen(q)); free(q); } else ev_null(out);
        return true;
    }
    if (d.null) { ev_null(out); return true; }
    const char* doc = ev_s(&d);
    if (FIS("JSON_STORAGE_SIZE")) { ev_int(out, (int64_t)strlen(doc)); return true; }
    if (!sj_valid(doc)) { ctx_error(c, "Invalid JSON text in argument 1 to function %s", f); ev_null(out); return true; }
    char* docc = sv_strdup(doc);                         // il testo può puntare a un buffer che le prossime valutazioni cambiano
    if (!docc) { ev_null(out); return true; }
    char* r = NULL;
    if (FIS("JSON_KEYS") || FIS("JSON_DEPTH") || FIS("JSON_PRETTY")) {
        const char* v = docc; size_t vl = strlen(docc);
        if (e->nargs > 1) {
            EvalVal pv; eval_expr(e->args[1], c, &pv);
            if (pv.null || !sj_extract(docc, ev_s(&pv), &v, &vl)) { free(docc); ev_null(out); return true; }
        }
        if (FIS("JSON_DEPTH")) { ev_int(out, sj_depth(v)); free(docc); return true; }
        if (FIS("JSON_PRETTY")) r = sj_pretty(docc);
        else {
            char* tmp = sv_malloc(vl + 1);                       // (strndup non c'è su MinGW)
            if (tmp) { memcpy(tmp, v, vl); tmp[vl] = '\0'; }
            r = tmp ? sj_keys(tmp, vl) : NULL;
            free(tmp);
        }
    } else if (FIS("JSON_CONTAINS")) {
        EvalVal cv; eval_expr(e->args[1], c, &cv);
        if (cv.null) { free(docc); ev_null(out); return true; }
        char* cand = sv_strdup(ev_s(&cv));
        const char* v = docc; size_t vl = strlen(docc);
        bool ok = cand && sj_valid(cand);
        if (ok && e->nargs > 2) {
            EvalVal pv; eval_expr(e->args[2], c, &pv);
            if (pv.null || !sj_extract(docc, ev_s(&pv), &v, &vl)) { free(cand); free(docc); ev_null(out); return true; }
        }
        if (!ok) { free(cand); free(docc); ctx_error(c, "%s", "Invalid JSON text in argument 2 to function JSON_CONTAINS"); ev_null(out); return true; }
        ev_int(out, sj_contains(v, vl, cand, strlen(cand)));
        free(cand); free(docc);
        return true;
    } else if (FIS("JSON_CONTAINS_PATH")) {
        EvalVal mv; eval_expr(e->args[1], c, &mv);
        bool all = !mv.null && !strcasecmp(ev_s(&mv), "all");
        int hits = 0, n = 0;
        for (int i = 2; i < e->nargs; i++) {
            EvalVal pv; eval_expr(e->args[i], c, &pv);
            const char* v; size_t vl;
            n++;
            if (!pv.null && sj_extract(docc, ev_s(&pv), &v, &vl)) hits++;
        }
        ev_int(out, all ? hits == n : hits > 0);
        free(docc);
        return true;
    } else if (FIS("JSON_SEARCH")) {
        EvalVal mv, sv; eval_expr(e->args[1], c, &mv);
        bool all = !mv.null && !strcasecmp(ev_s(&mv), "all");
        eval_expr(e->args[2], c, &sv);
        if (sv.null) { free(docc); ev_null(out); return true; }
        char* pat = sv_strdup(ev_s(&sv));
        r = pat ? sj_search(docc, all, pat) : NULL;
        free(pat);
    } else {                                              // JSON_MERGE_PATCH / JSON_MERGE_PRESERVE (a, b, ...)
        bool patch = FIS("JSON_MERGE_PATCH");
        r = docc; docc = NULL;
        for (int i = 1; r && i < e->nargs; i++) {
            EvalVal pv; eval_expr(e->args[i], c, &pv);
            if (pv.null) { free(r); r = NULL; break; }
            if (!sj_valid(ev_s(&pv))) { free(r); ctx_error(c, "Invalid JSON text in argument to function %s", f); ev_null(out); return true; }
            char* nr = patch ? sj_merge_patch(r, ev_s(&pv)) : sj_merge_preserve(r, ev_s(&pv));
            free(r);
            r = nr;
        }
    }
    free(docc);
    if (!r) { ev_null(out); return true; }
    if (!strncmp(f, "JSON_MERGE", 10)) { char* nr = sj_normalize(r, strlen(r)); free(r); r = nr; if (!r) { ev_null(out); return true; } }
    ev_set_text(c, out, r, strlen(r));
    free(r);
    return true;
}

// MAKE_SET(bit, s1, s2, ...): le stringhe dei bit accesi
static bool em_make_set(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    if (a[0].null) { ev_null(out); return true; }
    uint64_t bits = bit_operand(&a[0]);
    TextBuf tb = {0};
    int n = 0;
    for (int i = 1; i < e->nargs && i <= 64; i++) {
        if (!(bits >> (i - 1) & 1)) continue;
        EvalVal v; eval_expr(e->args[i], c, &v);
        if (v.null) continue;
        if (n++) tb_put(&tb, ",", 1);
        tb_put(&tb, ev_s(&v), strlen(ev_s(&v)));
    }
    if (!tb.p) { ev_set_text(c, out, "", 0); return true; }
    tb_result(c, out, &tb);
    return true;
}

// iniziali maiuscole
static bool em_initcap(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    const char* sv = ev_s(&a[0]);
    size_t n = strlen(sv);
    char* t = sv_malloc(n + 1);
    if (!t) { ev_null(out); return true; }
    bool start = true;
    for (size_t i = 0; i <= n; i++) {
        unsigned char ch = (unsigned char)sv[i];
        t[i] = (char)(ch >= 0x80 ? ch : start ? toupper(ch) : tolower(ch));
        start = !(isalnum(ch) || ch >= 0x80);
    }
    ev_set_text(c, out, t, n);
    free(t);
    return true;
}

// n-esimo pezzo (da 1; negativo: dalla fine)
static bool em_split_part(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    const char* sv = ev_s(&a[0]);
    char* sc = sv_strdup(sv);
    char* dl = sv_strdup(ev_s(&a[1]));
    long n = (long)ev_as_num(&a[2]);
    if (!sc || !dl || n == 0) { free(sc); free(dl); if (n == 0) ctx_error(c, "%s", "SPLIT_PART field position must not be zero"); ev_null(out); return true; }
    size_t dlen = strlen(dl);
    const char* parts[1024];
    size_t lens[1024];
    int np = 0;
    const char* p = sc;
    for (;;) {
        const char* q = dlen ? strstr(p, dl) : NULL;
        if (np < 1024) { parts[np] = p; lens[np] = q ? (size_t)(q - p) : strlen(p); np++; }
        if (!q) break;
        p = q + dlen;
    }
    long k = n > 0 ? n - 1 : np + n;
    if (k >= 0 && k < np) ev_set_text(c, out, parts[k], lens[k]); else ev_set_text(c, out, "", 0);
    free(sc); free(dl);
    return true;
}

// caratteri di from sostituiti da quelli di to (tolti se to è più corto)
static bool em_translate(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    char* sv = sv_strdup(ev_s(&a[0]));
    char* fr = sv_strdup(ev_s(&a[1]));
    char* to = sv_strdup(ev_s(&a[2]));
    if (!sv || !fr || !to) { free(sv); free(fr); free(to); ev_null(out); return true; }
    size_t tl = strlen(to), k = 0;
    for (size_t i = 0; sv[i]; i++) {
        char* hit = strchr(fr, sv[i]);
        if (!hit) { sv[k++] = sv[i]; continue; }
        size_t pos = (size_t)(hit - fr);
        if (pos < tl) sv[k++] = to[pos];
    }
    sv[k] = '\0';
    ev_set_text(c, out, sv, k);
    free(sv); free(fr); free(to);
    return true;
}

// CONV(n, da_base, a_base), basi 2..36
static bool em_conv(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    char b[256];
    int fb = (int)ev_as_num(&a[1]), tbase = (int)ev_as_num(&a[2]);
    if (fb < 0) fb = -fb;
    bool neg_out = tbase < 0;
    if (tbase < 0) tbase = -tbase;
    if (fb < 2 || fb > 36 || tbase < 2 || tbase > 36) { ev_null(out); return true; }
    const char* sv = ev_s(&a[0]);
    bool neg = *sv == '-';
    if (neg) sv++;
    uint64_t v = 0;
    for (; *sv; sv++) {
        int d = isdigit((unsigned char)*sv) ? *sv - '0' : isalpha((unsigned char)*sv) ? toupper((unsigned char)*sv) - 'A' + 10 : 99;
        if (d >= fb) break;
        v = v * (uint64_t)fb + (uint64_t)d;
    }
    if (neg && !neg_out) v = (uint64_t)(-(int64_t)v);
    char tmp[80];
    int k = 0;
    do { int d = (int)(v % (uint64_t)tbase); tmp[k++] = (char)(d < 10 ? '0' + d : 'A' + d - 10); v /= (uint64_t)tbase; } while (v && k < 79);
    int o = 0;
    if (neg && neg_out) b[o++] = '-';
    while (k) b[o++] = tmp[--k];
    ev_set_text(c, out, b, (size_t)o);
    return true;
}

static bool em_soundex(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    char b[256] = "";
    static const char* const CODE = "01230120022455012623010202";   // A..Z
    const char* sv = ev_s(&a[0]);
    int k = 0;
    char last = 0;
    for (; *sv && k < 64; sv++) {
        if (!isalpha((unsigned char)*sv)) continue;
        char u = (char)toupper((unsigned char)*sv);
        char d = CODE[u - 'A'];
        if (k == 0) { b[k++] = u; last = d; continue; }
        if (d != '0' && d != last) b[k++] = d;
        if (u != 'H' && u != 'W') last = d;
    }
    while (k > 0 && k < 4) b[k++] = '0';
    ev_set_text(c, out, b, (size_t)k);
    return true;
}

// OVERLAY(s PLACING r FROM n [FOR m])
static bool em_overlay(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    const char* sv = ev_s(&a[0]);
    size_t sl = strlen(sv);
    char* sc = sv_strdup(sv);
    char* r = sv_strdup(ev_s(&a[1]));
    long from = (long)ev_as_num(&a[2]);
    long len = na > 3 ? (long)ev_as_num(&a[3]) : (long)(r ? strlen(r) : 0);
    if (!sc || !r || from < 1) { free(sc); free(r); ev_null(out); return true; }
    size_t st = (size_t)(from - 1) < sl ? (size_t)(from - 1) : sl;
    size_t en = len < 0 ? st : st + (size_t)len < sl ? st + (size_t)len : sl;
    TextBuf tb = {0};
    tb_put(&tb, sc, st); tb_put(&tb, r, strlen(r)); tb_put(&tb, sc + en, sl - en);
    free(sc); free(r);
    if (!tb.p) { ev_set_text(c, out, "", 0); return true; }
    tb_result(c, out, &tb);
    return true;
}

// occorrenze del modello
static bool em_regexp_count(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    char* sv = sv_strdup(ev_s(&a[0]));
    char* pat = sv_strdup(ev_s(&a[1]));
    long n = 0;
    char rerr[200];
    bool owned = false;
    SvRegex* re = sv && pat ? sv_regex_cached(pat, false, rerr, sizeof(rerr), &owned) : NULL;
    if (sv && pat && !re) { free(sv); free(pat); ctx_error(c, "%s", "Invalid regular expression"); ev_null(out); return true; }
    size_t from = 0, so, eo, sl = sv ? strlen(sv) : 0;
    sv_regex_take_limit();
    while (re && from <= sl && sv_regex_search(re, sv, from, &so, &eo)) { n++; from = eo > so ? eo : so + 1; }
    if (owned) sv_regex_free(re);
    free(sv); free(pat);
    if (regex_limit_error(c, out)) return true;
    ev_int(out, n);
    return true;
}

// EXPORT_SET(bit, on, off [, sep [, n]])
static bool em_export_set(ASTExpr* e, EvalCtx* c, EvalVal* out, const char* f, size_t flen, EvalVal* a, int na) {
    uint64_t bits = bit_operand(&a[0]);
    char* on = sv_strdup(ev_s(&a[1]));
    char* off = sv_strdup(ev_s(&a[2]));
    char* sep = sv_strdup(na > 3 ? ev_s(&a[3]) : ",");
    int nb = na > 4 ? (int)ev_as_num(&a[4]) : 64;
    if (nb < 0 || nb > 64) nb = 64;
    TextBuf tb = {0};
    for (int i = 0; on && off && sep && i < nb; i++) {
        if (i) tb_put(&tb, sep, strlen(sep));
        const char* w = (bits >> i & 1) ? on : off;
        tb_put(&tb, w, strlen(w));
    }
    free(on); free(off); free(sep);
    if (!tb.p) { ev_set_text(c, out, "", 0); return true; }
    tb_result(c, out, &tb);
    return true;
}

// funzioni JSON di modifica / ricerca e funzioni di testo e date di PostgreSQL / MySQL
static bool eval_more(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    bool jmod = FIS("JSON_SET") || FIS("JSON_INSERT") || FIS("JSON_REPLACE") || FIS("JSON_REMOVE") ||
                FIS("JSON_ARRAY_APPEND") || FIS("JSON_ARRAY_INSERT");
    if (jmod) return em_json_modify(e, c, out, f, flen);
    if (!strncmp(f, "JSON_", 5)) return em_json(e, c, out, f, flen);
    static const char* const MORE[] = { "INITCAP", "SPLIT_PART", "TRANSLATE", "CHR", "CONV", "SOUNDEX", "OVERLAY", "DATE_TRUNC",
                                        "DATE_PART", "STARTS_WITH", "REGEXP_COUNT", "MAKE_SET", "EXPORT_SET" };
    bool mine = false;
    for (size_t i = 0; i < sizeof(MORE) / sizeof(MORE[0]) && !mine; i++) mine = f[0] == MORE[i][0] && !strcmp(f, MORE[i]);
    if (!mine) return false;
    int na = e->nargs < 8 ? e->nargs : 8;
    EvalVal a[8];
    for (int i = 0; i < na; i++) eval_expr(e->args[i], c, &a[i]);
    if (FIS("MAKE_SET")) return em_make_set(e, c, out, f, flen, a, na);   // MAKE_SET(bit, s1, s2, ...): le stringhe dei bit accesi
    for (int i = 0; i < na; i++) if (a[i].null) { ev_null(out); return true; }
    char b[256];
    if (FIS("INITCAP")) return em_initcap(e, c, out, f, flen, a, na);   // iniziali maiuscole
    if (FIS("SPLIT_PART")) return em_split_part(e, c, out, f, flen, a, na);   // n-esimo pezzo (da 1; negativo: dalla fine)
    if (FIS("TRANSLATE")) return em_translate(e, c, out, f, flen, a, na);   // caratteri di from sostituiti da quelli di to (tolti se to è più corto)
    if (FIS("CHR")) {                                  // carattere Unicode del codice
        long cp = (long)ev_as_num(&a[0]);
        size_t k = 0;
        if (cp < 0 || cp > 0x10FFFF) { ev_null(out); return true; }
        if (cp < 0x80) b[k++] = (char)cp;
        else if (cp < 0x800) { b[k++] = (char)(0xC0 | (cp >> 6)); b[k++] = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { b[k++] = (char)(0xE0 | (cp >> 12)); b[k++] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[k++] = (char)(0x80 | (cp & 0x3F)); }
        else { b[k++] = (char)(0xF0 | (cp >> 18)); b[k++] = (char)(0x80 | ((cp >> 12) & 0x3F)); b[k++] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[k++] = (char)(0x80 | (cp & 0x3F)); }
        ev_set_text(c, out, b, k);
        return true;
    }
    if (FIS("CONV")) return em_conv(e, c, out, f, flen, a, na);   // CONV(n, da_base, a_base), basi 2..36
    if (FIS("SOUNDEX")) return em_soundex(e, c, out, f, flen, a, na);
    if (FIS("OVERLAY")) return em_overlay(e, c, out, f, flen, a, na);   // OVERLAY(s PLACING r FROM n [FOR m])
    if (FIS("STARTS_WITH")) {
        const char* x = ev_s(&a[0]);
        char* y = sv_strdup(ev_s(&a[1]));
        ev_int(out, y && !strncmp(x, y, strlen(y)));
        free(y);
        return true;
    }
    if (FIS("REGEXP_COUNT")) return em_regexp_count(e, c, out, f, flen, a, na);   // occorrenze del modello
    if (FIS("EXPORT_SET")) return em_export_set(e, c, out, f, flen, a, na);   // EXPORT_SET(bit, on, off [, sep [, n]])
    // DATE_TRUNC('month', d) (PostgreSQL) e DATE_PART('year', d) = EXTRACT(YEAR FROM d)
    MyDT t;
    char unit[32];
    sv_strlcpy(unit, sizeof(unit), ev_s(&a[0]));
    for (char* q = unit; *q; q++) *q = (char)toupper((unsigned char)*q);
    if (!mydt_parse(ev_s(&a[1]), &t) || !t.has_date) { ev_null(out); return true; }
    if (FIS("DATE_PART")) {
        long v;
        if (!strcmp(unit, "YEAR")) v = t.y; else if (!strcmp(unit, "MONTH")) v = t.mo; else if (!strcmp(unit, "DAY")) v = t.d;
        else if (!strcmp(unit, "HOUR")) v = t.h; else if (!strcmp(unit, "MINUTE")) v = t.mi; else if (!strcmp(unit, "SECOND")) v = t.s;
        else if (!strcmp(unit, "QUARTER")) v = (t.mo - 1) / 3 + 1;
        else if (!strcmp(unit, "DOW")) { struct tm tmv = { 0 }; tmv.tm_year = t.y - 1900; tmv.tm_mon = t.mo - 1; tmv.tm_mday = t.d; tmv.tm_hour = 12; mktime(&tmv); v = tmv.tm_wday; }
        else if (!strcmp(unit, "DOY")) { struct tm tmv = { 0 }; tmv.tm_year = t.y - 1900; tmv.tm_mon = t.mo - 1; tmv.tm_mday = t.d; tmv.tm_hour = 12; mktime(&tmv); v = tmv.tm_yday + 1; }
        else { ctx_error(c, "Unknown DATE_PART unit '%s'", unit); ev_null(out); return true; }
        ev_int(out, v);
        return true;
    }
    bool keep_time = true;
    if (!strcmp(unit, "YEAR")) { t.mo = 1; t.d = 1; t.h = t.mi = t.s = 0; }
    else if (!strcmp(unit, "QUARTER")) { t.mo = (t.mo - 1) / 3 * 3 + 1; t.d = 1; t.h = t.mi = t.s = 0; }
    else if (!strcmp(unit, "MONTH")) { t.d = 1; t.h = t.mi = t.s = 0; }
    else if (!strcmp(unit, "WEEK")) {                          // al lunedì
        struct tm tmv = { 0 }; tmv.tm_year = t.y - 1900; tmv.tm_mon = t.mo - 1; tmv.tm_mday = t.d; tmv.tm_hour = 12; mktime(&tmv);
        int back = (tmv.tm_wday + 6) % 7;
        tmv.tm_mday -= back; mktime(&tmv);
        t.y = tmv.tm_year + 1900; t.mo = tmv.tm_mon + 1; t.d = tmv.tm_mday; t.h = t.mi = t.s = 0;
    }
    else if (!strcmp(unit, "DAY")) { t.h = t.mi = t.s = 0; }
    else if (!strcmp(unit, "HOUR")) { t.mi = t.s = 0; }
    else if (!strcmp(unit, "MINUTE")) { t.s = 0; }
    else if (!strcmp(unit, "SECOND")) {}
    else { ctx_error(c, "Unknown DATE_TRUNC unit '%s'", unit); ev_null(out); return true; }
    t.has_time = keep_time;
    t.us = 0;
    mydt_text(&t, true, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

// MATCH(colonne) AGAINST('parole'): punteggio di pertinenza (0 = nessuna corrispondenza)
static void eval_match_against(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    int nc = e->nargs - 2;
    EvalVal q, m;
    eval_expr(e->args[nc], c, &q);
    eval_expr(e->args[nc + 1], c, &m);
    if (q.null) { ev_null(out); return; }
    char* qs = sv_strdup(ev_s(&q));
    char** docs = sv_calloc((size_t)nc, sizeof(char*));
    bool oom = !qs || !docs;
    for (int i = 0; !oom && i < nc; i++) {
        EvalVal v;
        eval_expr(e->args[i], c, &v);
        if (!v.null && !(docs[i] = sv_strdup(ev_s(&v)))) oom = true;
    }
    if (oom) ctx_error(c, "%s", "Out of memory");
    bool boolean = m.is_int && m.inum == 1;
    if (!oom && !g_ftq && !(g_ftq = calloc(1, sizeof(FtQuery)))) { oom = true; ctx_error(c, "%s", "Out of memory"); }
    FtQuery* fq = g_ftq;
    if (!oom && (!fq->ready || fq->e != e || fq->gen != g_stmt_gen || fq->boolean != boolean || strncmp(fq->q, qs, sizeof(fq->q) - 1))) {
        memset(fq, 0, sizeof(*fq));                // ricerca nuova (o statement nuovo): analisi e statistiche
        fq->e = e; fq->gen = g_stmt_gen; fq->boolean = boolean;
        snprintf(fq->q, sizeof(fq->q), "%s", qs);
        ft_parse(fq);
        snprintf(fq->q, sizeof(fq->q), "%s", qs);   // (ft_parse l'ha resa minuscola: la chiave resta quella data)
        ft_stats(fq, e, c, nc);
        fq->ready = true;
    }
    double sc = oom ? 0 : ft_rank(fq, (const char* const*)docs, nc);
    for (int i = 0; docs && i < nc; i++) free(docs[i]);
    free(docs);
    free(qs);
    ev_num(out, sc);
}

static void eval_func(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    EvalVal a[3];
    int na = e->nargs < 3 ? e->nargs : 3;

    if (e->subkind == SUBK_UDF) { if (g_describe) { ev_null(out); return; } rt_eval_function(e, c, out); return; }
    if (eval_internal(e, c, out)) return;
    if (eval_sequence(e, c, out)) return;
    if (eval_more(e, c, out)) return;

    if (eval_mysql(e, c, out)) return;

    if (FIS("MATCH_AGAINST")) { eval_match_against(e, c, out); return; }

    // JSON_OBJECT / JSON_ARRAY: tutti gli argomenti (anche oltre 3); numeri così come sono, NULL -> null
    if (FIS("JSON_OBJECT") || FIS("JSON_ARRAY")) {
        bool obj = f[5] == 'O';
        if (obj && e->nargs % 2) { ctx_error(c, "%s", "JSON_OBJECT needs key, value pairs"); ev_null(out); return; }
        TextBuf tb = {0};
        tb_put(&tb, obj ? "{" : "[", 1);
        for (int i = 0; i < e->nargs; i++) {
            EvalVal v;
            eval_expr(e->args[i], c, &v);
            if (i) tb_put(&tb, obj && i % 2 ? ": " : ", ", 2);
            bool key = obj && i % 2 == 0;
            if (v.null) { if (key) { free(tb.p); ctx_error(c, "%s", "JSON_OBJECT key is NULL"); ev_null(out); return; } tb_put(&tb, "null", 4); continue; }
            const char* s = ev_s(&v);
            if (!key && (v.is_num || v.is_int)) { tb_put(&tb, s, strlen(s)); continue; }
            if (!key && sj_valid(s) && (*s == '{' || *s == '[')) { tb_put(&tb, s, strlen(s)); continue; }   // JSON annidato
            char* q = sj_quote(s);
            if (q) { tb_put(&tb, q, strlen(q)); free(q); }
        }
        tb_put(&tb, obj ? "}" : "]", 1);
        tb_result(c, out, &tb);
        return;
    }

    // funzioni che non valutano tutti gli argomenti subito
    if (FIS("COALESCE")) {
        for (int i = 0; i < e->nargs; i++) {
            eval_expr(e->args[i], c, out);
            if (!out->null) return;
        }
        ev_null(out);
        return;
    }
    if (FIS("IFNULL")) {
        eval_expr(e->args[0], c, out);
        if (out->null) eval_expr(e->args[1], c, out);
        return;
    }
    if (FIS("IF")) {
        EvalVal cond;
        eval_expr(e->args[0], c, &cond);
        eval_expr(e->args[ev_truth(&cond) == 1 ? 1 : 2], c, out);
        return;
    }
    if (FIS("CONCAT") || FIS("CONCAT_WS")) {
        bool ws = f[6] == '_';
        TextBuf tb = {0};
        EvalVal sep, v;
        if (ws) { eval_expr(e->args[0], c, &sep); if (sep.null) { ev_null(out); return; } }
        bool first = true;
        for (int i = ws ? 1 : 0; i < e->nargs; i++) {
            eval_expr(e->args[i], c, &v);
            if (v.null) { if (ws) continue; free(tb.p); ev_null(out); return; }   // CONCAT con un NULL = NULL
            const char* parts[2] = { ws && !first ? ev_s(&sep) : "", ev_s(&v) };
            for (int p = 0; p < 2; p++) tb_put(&tb, parts[p], strlen(parts[p]));
            first = false;
        }
        tb_result(c, out, &tb);
        return;
    }
    if (FIS("DATABASE") || FIS("SCHEMA")) {          // database corrente (NULL se nessuno)
        Database* db = c->x ? catalog_current_db(c->x->catalog) : NULL;
        if (db) ev_set_text(c, out, db->name, strlen(db->name));
        else if (c->x && catalog_sys_of_index(catalog_current_index(c->x->catalog))) {
            const char* sn = catalog_sys_schema_name(catalog_sys_of_index(catalog_current_index(c->x->catalog)));
            ev_set_text(c, out, sn, strlen(sn));
        }
        else ev_null(out);
        return;
    }
    if (FIS("VERSION")) { ev_set_text(c, out, "8.0.35-SegVault", 15); return; }
    if (FIS("LAST_INSERT_ID")) { ev_int(out, g_last_insert_id); return; }
    if (FIS("NOW") || FIS("CURRENT_TIMESTAMP") || FIS("CURDATE") || FIS("CURRENT_DATE")) {
        char buf[32];
        now_text(buf, sizeof(buf), FIS("CURDATE") || FIS("CURRENT_DATE"));
        ev_set_text(c, out, buf, strlen(buf));
        return;
    }

    for (int i = 0; i < na; i++) {
        eval_expr(e->args[i], c, &a[i]);
        if (a[i].null && (!FIS("NULLIF"))) { ev_null(out); return; }   // NULL in ingresso -> NULL
    }
    if (FIS("NULLIF")) {
        if (a[0].null) { ev_null(out); return; }
        if (!a[1].null && ev_cmp(&a[0], &a[1]) == 0) { ev_null(out); return; }
        ev_copy(out, &a[0]);
        return;
    }
    if (FIS("UPPER") || FIS("UCASE") || FIS("LOWER") || FIS("LCASE")) {
        bool up = f[0] == 'U';
        const char* src = ev_s(&a[0]);
        size_t l = strlen(src);
        char* buf = sv_malloc(l + 1);
        if (!buf) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return; }
        memcpy(buf, src, l);
        u8_case_inplace(buf, l, up);                    // UPPER('città') = 'CITTÀ' (prima solo ASCII)
        ev_set_text(c, out, buf, l);
        free(buf);
        return;
    }
    if (FIS("LENGTH"))        { ev_int(out, (int64_t)sv_bin_len(ev_s(&a[0]))); return; }   // byte veri
    if (!strncmp(f, "JSON_", 5)) {
        const char* doc = ev_s(&a[0]);
        if (FIS("JSON_VALID")) { ev_int(out, sj_valid(doc)); return; }
        if (FIS("JSON_UNQUOTE")) {
            char* u = sj_unquote(doc, strlen(doc));
            if (!u) { ev_null(out); return; }
            ev_set_text(c, out, u, strlen(u));
            free(u);
            return;
        }
        const char* vs = doc;
        size_t vl = strlen(doc);
        if (FIS("JSON_EXTRACT") || (FIS("JSON_LENGTH") && na == 2)) {
            if (!sj_extract(doc, ev_s(&a[1]), &vs, &vl)) { ev_null(out); return; }   // percorso assente: NULL
        } else if (!sj_valid(doc)) { ctx_error(c, "Invalid JSON text in argument 1 to %s", f); ev_null(out); return; }
        if (FIS("JSON_EXTRACT")) {
            if (*vs != '{' && *vs != '[') { ev_set_text(c, out, vs, vl); return; }
            char* nv = sj_normalize(vs, vl);                 // oggetti e array nella forma di MySQL
            if (!nv) { ev_null(out); return; }
            ev_set_text(c, out, nv, strlen(nv));
            free(nv);
            return;
        }
        if (FIS("JSON_TYPE")) { const char* t = sj_type(vs, vl); ev_set_text(c, out, t, strlen(t)); return; }
        ev_int(out, sj_length(vs, vl));
        return;
    }
    if (!strncmp(f, "CHAR", 4))      { ev_int(out, utf8_chars(ev_s(&a[0]))); return; }
    if (FIS("TRIM") || FIS("LTRIM") || FIS("RTRIM")) {
        const char* s = ev_s(&a[0]);
        const char* e2 = s + strlen(s);
        if (f[0] != 'R') while (*s == ' ') s++;
        if (f[0] != 'L') while (e2 > s && e2[-1] == ' ') e2--;
        ev_set_text(c, out, s, (size_t)(e2 - s));
        return;
    }
    if (FIS("SUBSTRING") || FIS("SUBSTR") || FIS("LEFT") || FIS("RIGHT")) {
        const char* s = ev_s(&a[0]);
        int chars = utf8_chars(s);
        int64_t start, count;
        if (FIS("LEFT"))       { start = 1; count = (int64_t)ev_as_num(&a[1]); }
        else if (FIS("RIGHT")) { count = (int64_t)ev_as_num(&a[1]); start = chars - count + 1; if (start < 1) start = 1; }
        else {
            start = (int64_t)ev_as_num(&a[1]);
            if (start < 0) start = chars + start + 1;        // posizioni negative: dalla fine
            count = e->nargs > 2 ? (int64_t)ev_as_num(&a[2]) : chars;
            if (start < 1) { ev_set_text(c, out, "", 0); return; }
        }
        if (count <= 0 || start > chars) { ev_set_text(c, out, "", 0); return; }
        const char* b0 = utf8_at(s, (int)(start - 1));
        const char* b1 = utf8_at(b0, (int)(count > chars ? chars : count));
        ev_set_text(c, out, b0, (size_t)(b1 - b0));
        return;
    }
    if (FIS("REPLACE")) {
        const char* s = ev_s(&a[0]), *from = ev_s(&a[1]), *to = ev_s(&a[2]);
        size_t fl = strlen(from), tl = strlen(to);
        TextBuf tb = {0};
        while (*s && !tb.oom) {
            if (fl && !strncmp(s, from, fl)) { tb_put(&tb, to, tl); s += fl; }
            else {
                const char* nx = fl ? strstr(s, from) : NULL;         // copia in blocco fino alla prossima occorrenza
                size_t run = nx ? (size_t)(nx - s) : strlen(s);
                tb_put(&tb, s, run);
                s += run;
            }
        }
        tb_result(c, out, &tb);
        return;
    }
    if (FIS("REVERSE")) {
        const char* s = ev_s(&a[0]);
        size_t l = strlen(s);
        char* buf = sv_malloc(l + 1);
        if (!buf) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return; }
        size_t k = 0;
        for (size_t i = l; i > 0; ) {                       // carattere UTF-8 intero
            size_t j = i - 1;
            while (j > 0 && ((unsigned char)s[j] & 0xC0) == 0x80) j--;
            memcpy(buf + k, s + j, i - j);
            k += i - j;
            i = j;
        }
        ev_set_text(c, out, buf, k);
        free(buf);
        return;
    }
    if (FIS("YEAR") || FIS("MONTH") || FIS("DAY")) {
        int y, m, d;
        if (sscanf(ev_s(&a[0]), "%d-%d-%d", &y, &m, &d) != 3) { ev_null(out); return; }
        ev_int(out, f[0] == 'Y' ? y : f[0] == 'M' ? m : d);
        return;
    }
    // numeriche
    double x = ev_as_num(&a[0]);
    // FLOOR / CEIL / ABS / MOD: esatti per interi e decimali (AUD-3: prima un double, sbagliato oltre 2^53 o 15 cifre)
    Dec ndx, ndr;
    if (FIS("ABS")) {
        if (a[0].is_int && a[0].inum != INT64_MIN) ev_int(out, a[0].inum < 0 ? -a[0].inum : a[0].inum);
        else if (a[0].is_int) { ctx_error(c, "%s", "BIGINT value is out of range in 'abs'"); ev_null(out); }
        else if (a[0].is_dec && ev_get_dec(&a[0], &ndx)) { ndx.neg = false; ev_dec(out, &ndx); }
        else ev_num(out, fabs(x));
        return;
    }
    if (FIS("SIGN"))  { ev_int(out, x > 0 ? 1 : x < 0 ? -1 : 0); return; }
    if (FIS("FLOOR") || !strncmp(f, "CEIL", 4)) {
        if (a[0].is_int) { ev_int(out, a[0].inum); return; }
        if (a[0].is_dec && ev_get_dec(&a[0], &ndx) && dec_floor_ceil(&ndx, f[0] != 'F', &ndr)) {
            int64_t iv;
            if (dec_to_i64(&ndr, &iv)) ev_int(out, iv); else ev_dec(out, &ndr);
            return;
        }
        double r = f[0] == 'F' ? floor(x) : ceil(x);
        if (r >= -9.2e18 && r <= 9.2e18) ev_int(out, (int64_t)r); else ev_num(out, r);
        return;
    }
    if (FIS("ROUND")) {
        double dd = e->nargs > 1 ? ev_as_num(&a[1]) : 0;
        if (a[0].is_dec) {            // decimale: esatto, con d cifre (ROUND(150.000, 2) = 150.00, come MySQL)
            Dec xd, r;
            int d = dd > DEC_MAX_SCALE ? DEC_MAX_SCALE : dd < -60 ? -60 : (int)dd;
            if (ev_get_dec(&a[0], &xd) && dec_round(&xd, d, &r)) { ev_dec(out, &r); return; }
        }
        if (dd > 15) { ev_copy(out, &a[0]); if (!out->is_num) ev_num(out, x); return; }   // più cifre di quante ne ha un double
        if (dd < -308) { ev_int(out, 0); return; }
        int d = (int)dd;
        if (a[0].is_int && d >= 0) { ev_int(out, a[0].inum); return; }
        double p = pow(10.0, d);
        double r = (x < 0 ? -floor(-x * p + 0.5) : floor(x * p + 0.5)) / p;   // metà lontano da zero
        if (d <= 0 && r >= -9.2e18 && r <= 9.2e18) ev_int(out, (int64_t)r); else ev_num(out, r);
        return;
    }
    if (FIS("MOD")) {
        bool ures = a[0].is_unsigned && ev_int_operand(&a[1]);       // come l'operatore %: tipo del dividendo
        if (a[0].is_int && a[1].is_int) {
            if (a[1].inum == 0) { ev_null(out); return; }
            if (a[1].inum == -1) { ev_int(out, 0); out->is_unsigned = ures; return; }
            ev_int(out, a[0].inum % a[1].inum);
            out->is_unsigned = ures;
            return;
        }
        Dec ndy;
        if (ev_dec_pair(&a[0], &a[1], &ndx, &ndy)) {                 // come l'operatore %
            if (dec_is_zero(&ndy) || !dec_mod(&ndx, &ndy, &ndr)) { ev_null(out); return; }
            ev_dec(out, &ndr);
            out->is_unsigned = ures;
            return;
        }
        double y = ev_as_num(&a[1]);
        if (y == 0) { ev_null(out); return; }
        ev_num(out, fmod(x, y));
        return;
    }
    if (!strncmp(f, "POW", 3)) { ev_num_range(c, out, pow(x, ev_as_num(&a[1])), "pow"); return; }
    if (FIS("SQRT"))    { if (x < 0) ev_null(out); else ev_num(out, sqrt(x)); return; }
    ev_null(out);
}

// chiave di DISTINCT negli aggregati: i numeri uguali hanno la stessa chiave (5 e 5.0), i testi restano distinti dai
// numeri; colonna _ci: 'Città' e 'CITTA' sono lo stesso valore
static void distinct_key(EvalVal* v, char* key, size_t kn) {
    Dec kd;
    if (v->is_int) snprintf(key, kn, "n%lld", (long long)v->inum);
    else if (v->is_dec && ev_get_dec(v, &kd)) { key[0] = 'n'; dec_key(&kd, key + 1, kn - 1); }
    else if (v->is_num && v->num == floor(v->num) && fabs(v->num) < 9e18) snprintf(key, kn, "n%lld", (long long)v->num);
    else if (v->is_num) snprintf(key, kn, "n%.17g", v->num);
    else {
        char* fk = v->ci ? ci_fold(ev_s(v)) : NULL;
        key[0] = 's';
        key_text(key + 1, kn - 1, fk ? fk : ev_s(v));
        free(fk);
    }
}

// ── accumulatore di un aggregato (COUNT / SUM / AVG / MIN / MAX): lo stesso per la valutazione su un gruppo di righe e
// per l'aggregazione durante la scansione (P1.14), così i due modi danno sempre lo stesso risultato

// GROUP_CONCAT ... ORDER BY: i pezzi in un max-heap per (chiavi, ordine d'arrivo). Il testo finale si taglia a
// GC_LIMIT byte, quindi il pezzo in cima (l'ultimo nell'ordine) si scarta appena quelli prima riempiono già il limite
// con il separatore: non comparirebbe comunque. La memoria resta limitata anche su milioni di righe (join grandi)
#define GC_LIMIT ((size_t)1024 * 1024)                  // group_concat_max_len (MySQL: 1024; qui più generoso)
typedef struct GcIt { char* text; size_t len; uint64_t seq; SortKey k[]; } GcIt;   // una sola malloc con i testi
struct GcHeap { GcIt** it; int n, cap, nk; uint64_t seq; size_t total; char flags[40]; };
static int gc_it_cmp(const struct GcHeap* h, const GcIt* a, const GcIt* b) {
    for (int k = 0; k < h->nk; k++) {
        int r = key_cmp(&a->k[k], &b->k[k]);                     // NULL per primi in ASC, come ORDER BY
        if (r) return h->flags[k] == 'D' ? -r : r;
    }
    return a->seq < b->seq ? -1 : a->seq > b->seq;               // a parità l'ordine delle righe (stabile)
}
static void gc_sift_down(struct GcHeap* h, int i, int n) {
    for (;;) {
        int l = 2 * i + 1, m = i;
        if (l < n && gc_it_cmp(h, h->it[l], h->it[m]) > 0) m = l;
        if (l + 1 < n && gc_it_cmp(h, h->it[l + 1], h->it[m]) > 0) m = l + 1;
        if (m == i) return;
        GcIt* t = h->it[i]; h->it[i] = h->it[m]; h->it[m] = t;
        i = m;
    }
}
static void gc_heap_free(struct GcHeap* h) {
    if (!h) return;
    for (int i = 0; i < h->n; i++) free(h->it[i]);
    free(h->it);
    free(h);
}
// un pezzo (text, len) con le chiavi della riga corrente; false = memoria esaurita
static bool gc_push(AggAcc* a, ASTExpr* e, EvalCtx* c, int nv, int no, const char* text, size_t len, size_t seplen) {
    struct GcHeap* h = a->gch;
    if (no > 39) no = 39;                                        // come i flag di ASC / DESC nel nome
    if (!h) {
        if (!(h = a->gch = sv_try_calloc(1, sizeof(*h)))) return false;
        h->nk = no;
        sscanf(e->col_name, "#gc %*d %*d %39s", h->flags);
    }
    if (h->n == h->cap) {
        int nc = h->cap ? h->cap * 2 : 16;
        GcIt** ni = realloc(h->it, (size_t)nc * sizeof(*ni));
        if (!ni) return false;
        h->it = ni; h->cap = nc;
    }
    EvalVal kv[40];
    size_t sz = sizeof(GcIt) + (size_t)no * sizeof(SortKey) + len + 1;
    for (int j = 0; j < no; j++) {
        eval_expr(e->args[nv + j], c, &kv[j]);
        if (!kv[j].null && !(kv[j].is_num && !kv[j].str)) sz += strlen(ev_s(&kv[j])) + 1;
    }
    GcIt* it = malloc(sz);
    if (!it) return false;
    char* p = (char*)&it->k[no];
    for (int j = 0; j < no; j++) {                               // key_set, con il testo nella stessa malloc
        SortKey* k = &it->k[j];
        const EvalVal* v = &kv[j];
        k->null = v->null; k->is_num = v->is_num; k->is_int = v->is_int; k->inum = v->inum; k->num = v->num;
        k->ci = v->ci && !v->is_num; k->is_dec = !v->null && v->is_dec; k->is_unsigned = !v->null && v->is_unsigned;
        k->str = NULL;
        if (!v->null && !(v->is_num && !v->str)) { size_t l = strlen(ev_s(v)); memcpy(p, ev_s(v), l + 1); k->str = p; p += l + 1; }
    }
    memcpy(p, text, len); p[len] = '\0';
    it->text = p; it->len = len; it->seq = h->seq++;
    if (h->n) h->total += seplen;
    h->total += len;
    int i = h->n++;                                              // sift up
    h->it[i] = it;
    while (i > 0 && gc_it_cmp(h, h->it[(i - 1) / 2], h->it[i]) < 0) {
        GcIt* t = h->it[i]; h->it[i] = h->it[(i - 1) / 2]; h->it[(i - 1) / 2] = t;
        i = (i - 1) / 2;
    }
    while (h->n > 1 && h->total - h->it[0]->len - seplen >= GC_LIMIT) {   // la cima cadrebbe tutta oltre il taglio
        h->total -= h->it[0]->len + seplen;
        free(h->it[0]);
        h->it[0] = h->it[--h->n];
        gc_sift_down(h, 0, h->n);
    }
    return true;
}
// i pezzi in ordine (heapsort sul posto), uniti con il separatore e tagliati nel testo dell'accumulatore
static bool gc_finish(AggAcc* a, const char* sep) {
    struct GcHeap* h = a->gch;
    a->gch = NULL;
    if (!h) return true;
    for (int n = h->n; n > 1; n--) {
        GcIt* t = h->it[0]; h->it[0] = h->it[n - 1]; h->it[n - 1] = t;
        gc_sift_down(h, 0, n - 1);
    }
    size_t seplen = strlen(sep);
    for (int i = 0; i < h->n && !a->gc.oom; i++) {
        if (i) tb_put(&a->gc, sep, seplen);
        tb_put(&a->gc, h->it[i]->text, h->it[i]->len);
        if (!a->gc.oom && a->gc.n > GC_LIMIT) { a->gc.n = GC_LIMIT; a->gc.p[GC_LIMIT] = '\0'; break; }
    }
    a->gc_any = h->n > 0;
    gc_heap_free(h);
    return !a->gc.oom;
}

int agg_kind(const char* f) {
    return !strcmp(f, "COUNT") ? AGG_COUNT : !strcmp(f, "SUM") ? AGG_SUM : !strcmp(f, "AVG") ? AGG_AVG
         : !strcmp(f, "MIN") ? AGG_MIN : !strcmp(f, "MAX") ? AGG_MAX
         : !strncmp(f, "STD", 3) || !strncmp(f, "VAR", 3) ? AGG_STAT : !strncmp(f, "BIT_", 4) ? AGG_BIT
         : !strncmp(f, "BOOL_", 5) || !strcmp(f, "EVERY") ? AGG_BOOL
         : !strcmp(f, "JSON_ARRAYAGG") || !strcmp(f, "JSON_OBJECTAGG") ? AGG_JSON : AGG_OTHER;
}
void agg_acc_init(AggAcc* a, const ASTExpr* e) {
    memset(a, 0, sizeof(*a));
    a->all_int = true;
    a->dec_ok = true;
    a->kind = !strcmp(e->func, "GROUP_CONCAT") ? AGG_GCONCAT : agg_kind(e->func);
    a->op = !strcmp(e->func, "BIT_XOR") ? 'X' : !strcmp(e->func, "BIT_OR") || !strcmp(e->func, "BOOL_OR") ? 'O' : 'A';
    a->bits = a->op == 'A' ? UINT64_MAX : 0;
    a->truth = -1;
    dec_from_i64(0, &a->dsum);
}
void agg_acc_free(AggAcc* a) {
    if (a->seen) { sm_free(a->seen); free(a->seen); a->seen = NULL; }
    svsb_free(&a->gc);
    gc_heap_free(a->gch);
    a->gch = NULL;
}
// P1.14: aggregato calcolabile riga per riga con un accumulatore: COUNT / SUM / AVG / MIN / MAX (anche DISTINCT;
// COUNT(DISTINCT a, b, ...)), GROUP_CONCAT (anche con ORDER BY). Gli argomenti li controlla chi chiama
bool agg_streamable(const ASTExpr* e) {
    if (!strcmp(e->func, "GROUP_CONCAT")) {
        int nv = 1, no = 0;
        if (sscanf(e->col_name, "#gc %d %d", &nv, &no) < 2) return false;
        return no >= 0 && no <= 39 && nv >= 1 && e->nargs == nv + no + 1;
    }
    int k = agg_kind(e->func);
    if (k == AGG_OTHER) return false;
    if (k == AGG_JSON) return e->nargs == (!strcmp(e->func, "JSON_OBJECTAGG") ? 2 : 1);
    if (e->nargs == 0) return k == AGG_COUNT;
    if (e->nargs > 1) return k == AGG_COUNT && e->agg_distinct;
    return true;
}
static bool acc_seen(AggAcc* a, const char* key, bool* dup, EvalCtx* c) {
    if (!a->seen && !(a->seen = sv_try_calloc(1, sizeof(StrMap)))) { ctx_error(c, "%s", "Out of memory"); return false; }
    SMSlot* sl = sm_slot(a->seen, key, true);
    if (!sl) { ctx_error(c, "%s", "Out of memory"); return false; }
    *dup = sl->val >= 0;
    sl->val = 1;
    return true;
}
// una riga per l'aggregato e (stesse regole della valutazione su un gruppo di righe, eval_aggregate / eval_group_concat);
// false = memoria esaurita (errore nel contesto)
bool agg_acc_row(AggAcc* a, ASTExpr* e, EvalCtx* c) {
    EvalVal v;
    if (a->kind == AGG_GCONCAT) {
        if (a->gc_full) return true;
        int nv = 1, no = 0;
        sscanf(e->col_name, "#gc %d %d", &nv, &no);
        const char* sep = e->args[e->nargs - 1]->str_val ? e->args[e->nargs - 1]->str_val : ",";
        TextBuf tb = {0};
        const char* s;
        if (nv == 1) {                                           // un valore (il caso comune): niente testo temporaneo
            eval_expr(e->args[0], c, &v);
            if (v.null) return true;
            s = ev_s(&v);
        } else {
            for (int i = 0; i < nv; i++) {
                eval_expr(e->args[i], c, &v);
                if (v.null) { free(tb.p); return true; }        // una riga con un NULL non conta (come MySQL)
                const char* si = ev_s(&v);
                tb_put(&tb, si, strlen(si));
            }
            tb_put(&tb, "", 1);
            if (tb.oom) { free(tb.p); ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); return false; }
            s = tb.p;
        }
        if (e->agg_distinct) {
            char key[KEY_BUF];
            key_text(key, sizeof(key), s);
            bool dup = false;
            if (!acc_seen(a, key, &dup, c)) { free(tb.p); return false; }
            if (dup) { free(tb.p); return true; }
        }
        size_t len = strlen(s), seplen = strlen(sep);
        bool ok;
        if (no > 0) ok = gc_push(a, e, c, nv, no, s, len, seplen);
        else {
            if (a->gc_any) tb_put(&a->gc, sep, seplen);
            tb_put(&a->gc, s, len);
            a->gc_any = true;
            if (!a->gc.oom && a->gc.n > GC_LIMIT) { a->gc.n = GC_LIMIT; a->gc.p[GC_LIMIT] = '\0'; a->gc_full = true; }
            ok = !a->gc.oom;
        }
        free(tb.p);
        if (!ok) ctx_error(c, "%s", "Out of memory in GROUP_CONCAT");
        return ok;
    }
    if (a->kind == AGG_JSON) {                                   // JSON_ARRAYAGG(v), JSON_OBJECTAGG(k, v): anche i NULL
        EvalVal val;
        eval_expr(e->args[0], c, &v);
        if (c->err[0]) return false;
        tb_put(&a->gc, a->count ? ", " : !strcmp(e->func, "JSON_OBJECTAGG") ? "{" : "[", a->count ? 2 : 1);
        if (e->nargs == 2) {
            if (v.null) { ctx_error(c, "%s", "JSON_OBJECTAGG key is NULL"); return false; }
            char* q = sj_quote(ev_s(&v));
            if (!q) { ctx_error(c, "%s", "Out of memory"); return false; }
            tb_put(&a->gc, q, strlen(q));
            free(q);
            tb_put(&a->gc, ": ", 2);
            eval_expr(e->args[1], c, &val);
        } else ev_copy(&val, &v);
        if (val.null) tb_put(&a->gc, "null", 4);
        else {
            const char* sv = ev_s(&val);
            if (val.is_num || (sj_valid(sv) && (*sv == '{' || *sv == '['))) tb_put(&a->gc, sv, strlen(sv));
            else { char* q = sj_quote(sv); if (q) { tb_put(&a->gc, q, strlen(q)); free(q); } else a->gc.oom = true; }
        }
        a->count++;
        if (a->gc.oom) { ctx_error(c, "%s", a->gc.toolong ? "String result longer than 16 MB" : "Out of memory"); return false; }
        return true;
    }
    if (e->nargs == 0) { a->count++; return true; }              // COUNT(*)
    if (e->nargs > 1) {                                          // COUNT(DISTINCT a, b, ...): righe con un NULL escluse
        SvStrBuf kb = {0};
        for (int i = 0; i < e->nargs; i++) {
            eval_expr(e->args[i], c, &v);
            if (v.null) { svsb_free(&kb); return true; }
            char key[KEY_BUF];
            distinct_key(&v, key, sizeof(key));
            svsb_printf(&kb, "%u:%s", (unsigned)strlen(key), key);
        }
        if (kb.oom) { svsb_free(&kb); ctx_error(c, "%s", "Out of memory"); return false; }
        bool dup = false;
        bool ok = acc_seen(a, kb.p, &dup, c);
        svsb_free(&kb);
        if (ok && !dup) a->count++;
        return ok;
    }
    eval_expr(e->args[0], c, &v);
    if (v.null) return true;
    if (e->agg_distinct) {
        char key[KEY_BUF];
        distinct_key(&v, key, sizeof(key));
        bool dup = false;
        if (!acc_seen(a, key, &dup, c)) return false;
        if (dup) return true;
    }
    return agg_acc_step(a, &v, c);
}
// un valore non NULL (già filtrato per DISTINCT); false = memoria esaurita (errore già nel contesto)
bool agg_acc_step(AggAcc* a, EvalVal* v, EvalCtx* c) {
    bool mm = a->kind == AGG_MIN || a->kind == AGG_MAX;
    a->count++;
    if (a->kind == AGG_STAT) {
        double x = ev_as_num(v), d = x - a->mean;
        a->mean += d / (double)a->count;
        a->m2 += d * (x - a->mean);
        return true;
    }
    if (a->kind == AGG_BIT) {
        uint64_t x = bit_operand(v);
        if (a->op == 'A') a->bits &= x; else if (a->op == 'O') a->bits |= x; else a->bits ^= x;
        return true;
    }
    if (a->kind == AGG_BOOL) {
        int t = ev_truth(v);
        a->truth = a->truth < 0 ? t : a->op == 'O' ? (a->truth || t) : (a->truth && t);
        return true;
    }
    if (v->is_num || !mm) {
        double d = ev_as_num(v);
        a->sum += d;
        // MO5: solo interi senza overflow: la somma esatta è isum, il decimale si costruisce quando serve
        bool int_only = v->is_int && a->all_int && !a->overflow && !a->dfold;
        if (int_only && !mm) {
            int64_t t;
            if (__builtin_add_overflow(a->isum, v->inum, &t)) int_only = false;
        }
        if (a->dec_ok && !mm && !int_only) {
            if (!a->dfold) { dec_from_i64(a->isum, &a->dsum); a->dfold = true; }   // isum è ancora esatto qui
            Dec vd;
            if (ev_get_dec(v, &vd)) {
                if (v->is_dec) a->any_dec = true;
                if (vd.scale > a->max_scale) a->max_scale = vd.scale;
                if (!dec_add(&a->dsum, &vd, &a->dsum)) a->dec_ok = false;
            } else a->dec_ok = false;                // un double o un testo: la somma resta double
        }
        if (v->is_int && !a->overflow) { if (__builtin_add_overflow(a->isum, v->inum, &a->isum)) a->overflow = true; }
        else a->all_int = false;
    }
    if (mm && (!a->have_best || (a->kind == AGG_MIN ? ev_cmp(v, &a->best) < 0 : ev_cmp(v, &a->best) > 0))) {
        ev_copy(&a->best, v);
        // il testo (anche quello esatto di un decimale) punta alla riga: copia, perché la riga cambia (durante la
        // scansione che aggrega è la vista della pagina, riscritta a ogni riga)
        if (a->best.str && a->best.str != a->best.buf) {
            EvalVal keep = a->best;
            if (!ev_text_long(&a->best, keep.str, strlen(keep.str))) { ctx_error(c, "%s", "Out of memory"); return false; }
            a->best.is_num = keep.is_num; a->best.is_int = keep.is_int; a->best.is_dec = keep.is_dec;
            a->best.is_unsigned = keep.is_unsigned;
            a->best.inum = keep.inum; a->best.num = keep.num; a->best.ci = keep.ci;
        }
        a->have_best = true;
    }
    return true;
}
static void agg_acc_final(AggAcc* a, const ASTExpr* e, EvalCtx* c, EvalVal* out) {
    if (a->kind == AGG_GCONCAT) {                                // il testo resta dell'accumulatore (chi lo usa lo copia)
        if (a->gch && !gc_finish(a, e->args[e->nargs - 1]->str_val ? e->args[e->nargs - 1]->str_val : ",")) {
            ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); ev_null(out); return;
        }
        if (!a->gc_any) { ev_null(out); return; }
        out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->is_unsigned = false;
        out->str = a->gc.p ? a->gc.p : "";
        return;
    }
    if (a->kind == AGG_JSON) {                                   // chiusa una volta sola (HAVING e SELECT la rileggono)
        if (!a->count) { ev_null(out); return; }
        if (!a->gc_full) { tb_put(&a->gc, !strcmp(e->func, "JSON_OBJECTAGG") ? "}" : "]", 1); a->gc_full = true; }
        if (a->gc.oom) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return; }
        out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->is_unsigned = false;
        out->str = a->gc.p;
        return;
    }
    if (a->kind == AGG_COUNT) { ev_int(out, a->count); return; }
    if (a->kind == AGG_BIT) { ev_unsigned(c, out, a->bits); return; }   // nessun valore: BIT_AND = tutti 1, gli altri 0
    if (a->count == 0) { ev_null(out); return; }                 // SUM/AVG/MIN/MAX di nessun valore = NULL
    if (a->kind == AGG_BOOL) { ev_int(out, a->truth); return; }
    if (a->kind == AGG_STAT) {
        // varianza / deviazione: _POP (e STD, STDDEV, VARIANCE come MySQL) divide per n, _SAMP per n - 1
        bool samp = strstr(e->func, "SAMP") != NULL;
        if (samp && a->count < 2) { ev_null(out); return; }
        double var = a->m2 / (double)(samp ? a->count - 1 : a->count);
        ev_num(out, !strncmp(e->func, "VAR", 3) ? var : sqrt(var));
        return;
    }
    if (a->kind == AGG_SUM) {
        if (a->all_int && !a->overflow) ev_int(out, a->isum);
        else if (a->dec_ok) ev_dec(out, &a->dsum);   // DECIMAL o interi oltre BIGINT: esatto, con la scala della colonna (come MySQL)
        else ev_num(out, a->sum);
        return;
    }
    if (a->kind == AGG_AVG) {
        Dec cnt, q, ds = a->dsum;
        if (!a->dfold) dec_from_i64(a->isum, &ds);
        dec_from_i64(a->count, &cnt);
        // DECIMAL e anche interi: AVG(int) = DECIMAL con scala 4 in MySQL (7.3333, non 7.33333333333333)
        if (a->dec_ok && dec_div(&ds, &cnt, a->max_scale + DEC_DIV_INC, &q)) { ev_dec(out, &q); return; }
        ev_num(out, a->sum / (double)a->count);
        return;
    }
    ev_copy(out, &a->best);
}

// P1.14: aggregati calcolati durante la scansione (plan_load): per gruppo gli accumulatori di ogni aggregato della
// query, a blocchi che non si spostano (l'EvalVal di MIN / MAX può puntare al suo buffer interno)


static void eval_aggregate(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    // calcolato durante la scansione (P1.14): l'unità corrente è il gruppo
    if (c->gaggs && e->agg_slot > 0 && e->agg_slot <= c->gaggs->nagg && c->win_row >= 0 && c->win_row < c->gaggs->ngroups) {
        agg_acc_final(gagg_acc(c->gaggs, c->win_row, e->agg_slot - 1), e, c, out);
        return;
    }
    if (!c->grp) { ctx_error(c, "%s", "Aggregate used outside of a group"); ev_null(out); return; }
    if (!strcmp(e->func, "GROUP_CONCAT")) { eval_group_concat(e, c, out); return; }
    if (agg_kind(e->func) == AGG_JSON) {
        Tuple** saved = c->cur;
        AggAcc acc;
        agg_acc_init(&acc, e);
        for (int k = 0; k < c->ngrp && !c->err[0] && !sv_yield_cancelled(c->may_yield); k++) { c->cur = c->grp[k]; if (!agg_acc_row(&acc, e, c)) break; }
        c->cur = saved;
        if (c->err[0]) ev_null(out);
        else {
            agg_acc_final(&acc, e, c, out);
            if (!out->null) ev_set_text(c, out, out->str, strlen(out->str));   // il testo è dell'accumulatore
        }
        agg_acc_free(&acc);
        return;
    }
    bool count_star = e->nargs == 0;
    if (count_star) { ev_int(out, c->ngrp); return; }

    Tuple** saved = c->cur;
    AggAcc acc;
    agg_acc_init(&acc, e);
    EvalVal v;
    StrMap seen = {0};
    for (int k = 0; k < c->ngrp && !sv_yield_cancelled(c->may_yield); k++) {
        c->cur = c->grp[k];
        if (e->nargs > 1) {                                      // COUNT(DISTINCT a, b, ...): righe con un NULL escluse
            SvStrBuf kb = {0};
            bool any_null = false;
            for (int i = 0; i < e->nargs && !any_null; i++) {
                eval_expr(e->args[i], c, &v);
                if (v.null) { any_null = true; break; }
                char key[KEY_BUF];
                distinct_key(&v, key, sizeof(key));
                svsb_printf(&kb, "%u:%s", (unsigned)strlen(key), key);   // lunghezza in testa: chiave composta univoca
            }
            if (any_null || kb.oom) { bool oom = kb.oom; svsb_free(&kb); if (oom) { ctx_error(c, "%s", "Out of memory"); break; } continue; }
            SMSlot* sl = sm_slot(&seen, kb.p, true);
            svsb_free(&kb);
            if (!sl) { ctx_error(c, "%s", "Out of memory"); break; }
            if (sl->val >= 0) continue;
            sl->val = 1;
            acc.count++;
            continue;
        }
        eval_expr(e->args[0], c, &v);
        if (v.null) continue;
        if (e->agg_distinct) {                                   // COUNT/SUM/AVG(DISTINCT x)
            char key[KEY_BUF];
            distinct_key(&v, key, sizeof(key));
            SMSlot* sl = sm_slot(&seen, key, true);
            if (!sl) { ctx_error(c, "%s", "Out of memory"); break; }
            if (sl->val >= 0) continue;
            sl->val = 1;
        }
        if (!agg_acc_step(&acc, &v, c)) break;
    }
    sm_free(&seen);
    c->cur = saved;
    agg_acc_final(&acc, e, c, out);
}

void eval_expr(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    out->ci = false;                       // lo imposta solo la lettura di una colonna _ci (e chi la copia)
    out->is_unsigned = false;              // lo imposta solo un intero senza segno (CAST, colonna UNSIGNED)
    if (!e) { ev_null(out); return; }
    switch (e->type) {
        case EXPR_NULL:   ev_null(out); return;
        case EXPR_INT:    ev_int(out, e->int_val); return;
        case EXPR_FLOAT:  if (e->col_name[0]) ev_dec_text(out, e->col_name, false); else ev_num(out, e->float_val); return;
        case EXPR_STRING: out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->is_unsigned = false; out->str = e->str_val ? e->str_val : ""; return;
        case EXPR_COLUMN: {
            if (e->bound < 0) {                                  // alias della SELECT
                int k = -e->bound - 1;
                if (k < c->nsel) { eval_expr(c->sel[k], c, out); return; }
                ev_null(out);
                return;
            }
            if (e->bound == 0) { ctx_error(c, "Unresolved column '%s'", e->col_name); ev_null(out); return; }
            if (e->rt_const) {                                   // variabile della routine in esecuzione
                int s = BOUND_SRC(e->bound), col = BOUND_COL(e->bound);
                const TableSchema* rts = NULL;
                Tuple* t = c->x ? rt_scope_row(c->x->routine, s, &rts) : NULL;
                if (!t || !rts || col >= t->num_values || col >= rts->num_columns) { ev_null(out); return; }
                ev_from_col(out, &t->values[col], &rts->columns[col]);
                return;
            }
            const EvalCtx* cc = c;
            for (int k = 0; k < e->outer && cc; k++) cc = cc->outer;   // colonna della query esterna
            int s = BOUND_SRC(e->bound), col = BOUND_COL(e->bound);
            Tuple* t = (cc && cc->cur && s < cc->nsrc) ? cc->cur[s] : NULL;
            if (!t || col >= t->num_values) { ev_null(out); return; }
            ev_from_col(out, &t->values[col], &cc->src[s].ts->columns[col]);
            out->ci = col_is_ci(cc->src[s].ts, col);
            return;
        }
        case EXPR_SUBQUERY: eval_subquery(e, c, out); return;
        case EXPR_WINDOW:
            if (!c->win || !e->win || !c->win[e->win->slot]) { ctx_error(c, "%s", "Window function used outside of SELECT / ORDER BY"); ev_null(out); return; }
            ev_from_oval(out, &c->win[e->win->slot][c->win_row]);
            return;
        case EXPR_CASE: {
            EvalVal a, w;
            if (e->left) eval_expr(e->left, c, &a);
            for (int i = 0; i + 1 < e->nargs; i += 2) {
                bool hit;
                if (e->left) {                                   // CASE x WHEN v THEN ...: x = v
                    eval_expr(e->args[i], c, &w);
                    hit = !a.null && !w.null && ev_cmp(&a, &w) == 0;
                } else {
                    hit = eval_cond(e->args[i], c);
                }
                if (hit) { eval_expr(e->args[i + 1], c, out); return; }
            }
            if (e->right) eval_expr(e->right, c, out); else ev_null(out);
            return;
        }
        case EXPR_AGG:  eval_aggregate(e, c, out); return;
        case EXPR_FUNC: eval_func(e, c, out); return;
        case EXPR_STAR: ev_null(out); return;
        case EXPR_UNARY: {
            EvalVal a;
            eval_expr(e->left, c, &a);
            switch (e->op) {
                case OP_IS_NULL:     ev_int(out, a.null); return;
                case OP_IS_NOT_NULL: ev_int(out, !a.null); return;
                case OP_NOT: {
                    int t = ev_truth(&a);
                    if (t < 0) ev_null(out); else ev_int(out, !t);
                    return;
                }
                case OP_NEG:
                    if (a.null) { ev_null(out); return; }
                    if (a.is_int && a.inum != INT64_MIN) ev_int(out, -a.inum);
                    else if (a.is_int) { ctx_error(c, "%s", "BIGINT value is out of range in '-(-9223372036854775808)'"); ev_null(out); }
                    else {
                        Dec d;
                        if (a.is_dec && ev_get_dec(&a, &d)) { if (d.n) d.neg = !d.neg; ev_dec(out, &d); }
                        else ev_num(out, -ev_as_num(&a));
                    }
                    return;
                default: ev_null(out); return;
            }
        }
        case EXPR_BINARY: {
            if (e->op == OP_AND || e->op == OP_OR) {             // logica a tre valori, con cortocircuito
                EvalVal a, b;
                eval_expr(e->left, c, &a);
                int ta = ev_truth(&a);
                if (e->op == OP_AND && ta == 0) { ev_int(out, 0); return; }
                if (e->op == OP_OR && ta == 1)  { ev_int(out, 1); return; }
                eval_expr(e->right, c, &b);
                int tb = ev_truth(&b);
                if (e->op == OP_AND) { if (tb == 0) ev_int(out, 0); else if (ta < 0 || tb < 0) ev_null(out); else ev_int(out, 1); }
                else                 { if (tb == 1) ev_int(out, 1); else if (ta < 0 || tb < 0) ev_null(out); else ev_int(out, 0); }
                return;
            }
            EvalVal a, b;
            if ((e->op == OP_LIKE || e->op == OP_NOT_LIKE) && e->right && e->right->type == EXPR_BINARY && e->right->op == OP_ESCAPE) {
                EvalVal x;
                eval_expr(e->left, c, &a);
                eval_expr(e->right->left, c, &b);
                eval_expr(e->right->right, c, &x);
                if (a.null || b.null || x.null) { ev_null(out); return; }
                const char* es = ev_s(&x);
                if (strlen(es) != 1) { ev_null(out); return; }     // ESCAPE vuoto o lungo: nessun risultato
                bool m = like_match_cs(ev_s(&a), ev_s(&b), es[0], (coll_kind(e->left) | coll_kind(e->right->left)) == 1);
                ev_int(out, e->op == OP_LIKE ? m : !m);
                return;
            }
            eval_expr(e->left, c, &a);
            eval_expr(e->right, c, &b);
            if (a.null || b.null) { ev_null(out); return; }
            int ck = coll_kind(e->left) | coll_kind(e->right);     // collation esplicita: vale per entrambi gli operandi
            if (ck == 1) a.ci = b.ci = false;
            else if (ck == 2) { if (!a.is_num) a.ci = true; if (!b.is_num) b.ci = true; }
            switch (e->op) {
                case OP_EQ: ev_int(out, ev_cmp(&a, &b) == 0); return;
                case OP_NEQ: ev_int(out, ev_cmp(&a, &b) != 0); return;
                case OP_LT: ev_int(out, ev_cmp(&a, &b) < 0); return;
                case OP_GT: ev_int(out, ev_cmp(&a, &b) > 0); return;
                case OP_LE: ev_int(out, ev_cmp(&a, &b) <= 0); return;
                case OP_GE: ev_int(out, ev_cmp(&a, &b) >= 0); return;
                case OP_LIKE:     ev_int(out, like_match_cs(ev_s(&a), ev_s(&b), '\\', ck == 1)); return;
                case OP_NOT_LIKE: ev_int(out, !like_match_cs(ev_s(&a), ev_s(&b), '\\', ck == 1)); return;
                case OP_PLUS: case OP_MINUS: case OP_MUL: {
                    // un intero UNSIGNED rende UNSIGNED il risultato: fuori da [0, 2^64-1] è l'errore di MySQL
                    if ((a.is_unsigned || b.is_unsigned) && ev_int_operand(&a) && ev_int_operand(&b) &&
                        uint_arith(c, out, e->op, &a, &b)) return;
                    Dec dx, dy, dr;
                    if (ev_dec_pair(&a, &b, &dx, &dy)) {             // decimali esatti (scala: max per + -, somma per *)
                        bool ok = e->op == OP_PLUS ? dec_add(&dx, &dy, &dr) : e->op == OP_MINUS ? dec_sub(&dx, &dy, &dr) : dec_mul(&dx, &dy, &dr);
                        if (ok) { ev_dec(out, &dr); return; }
                        ctx_error(c, "%s", "DECIMAL value is out of range (more than 81 digits)");
                        ev_null(out);
                        return;
                    }
                    double x = ev_as_num(&a), y = ev_as_num(&b);
                    bool ints = (a.is_int || (!a.is_num && x == (double)(int64_t)x && strpbrk(ev_s(&a), ".eE") == NULL)) &&
                                (b.is_int || (!b.is_num && y == (double)(int64_t)y && strpbrk(ev_s(&b), ".eE") == NULL));
                    if (ints) {
                        int64_t xi = a.is_int ? a.inum : (int64_t)x, yi = b.is_int ? b.inum : (int64_t)y, r;
                        bool ovf = e->op == OP_PLUS  ? __builtin_add_overflow(xi, yi, &r)
                                 : e->op == OP_MINUS ? __builtin_sub_overflow(xi, yi, &r)
                                                     : __builtin_mul_overflow(xi, yi, &r);
                        if (!ovf) { ev_int(out, r); return; }
                        ctx_error(c, "%s", "Integer result out of range (64 bit)");
                        ev_null(out);
                        return;
                    }
                    ev_num_range(c, out, e->op == OP_PLUS ? x + y : e->op == OP_MINUS ? x - y : x * y,
                                 e->op == OP_PLUS ? "+" : e->op == OP_MINUS ? "-" : "*");
                    return;
                }
                case OP_MOD: {                                   // come MOD(a, b)
                    // MySQL: il resto è UNSIGNED se lo è il dividendo e il divisore è un intero (con un DECIMAL o
                    // un testo resta con segno). Il valore non può essere negativo con un dividendo unsigned.
                    bool ures = a.is_unsigned && ev_int_operand(&b);
                    Dec dx, dy, dr;
                    if (ev_dec_pair(&a, &b, &dx, &dy)) {
                        if (dec_is_zero(&dy) || !dec_mod(&dx, &dy, &dr)) { ev_null(out); return; }
                        ev_dec(out, &dr);
                        out->is_unsigned = ures;
                        return;
                    }
                    if (a.is_int && b.is_int) {
                        if (b.inum == 0) { ev_null(out); return; }
                        ev_int(out, b.inum == -1 ? 0 : a.inum % b.inum);
                        out->is_unsigned = ures;
                        return;
                    }
                    double y = ev_as_num(&b);
                    if (y == 0) { ev_null(out); return; }
                    ev_num(out, fmod(ev_as_num(&a), y));
                    return;
                }
                case OP_DIV: {
                    Dec dx, dy, dr;
                    // DECIMAL, e anche intero / intero: in MySQL 7 / 2 = 3.5000 (DECIMAL con scala 0 + 4), non 3.5
                    if (ev_dec_pair(&a, &b, &dx, &dy) || (a.is_int && b.is_int && ev_get_dec(&a, &dx) && ev_get_dec(&b, &dy))) {   // scala del dividendo + 4 (div_precision_increment)
                        if (dec_is_zero(&dy) || !dec_div(&dx, &dy, dx.scale + DEC_DIV_INC, &dr)) { ev_null(out); return; }
                        ev_dec(out, &dr);
                        return;
                    }
                    double y = ev_as_num(&b);
                    if (y == 0) { ev_null(out); return; }            // divisione per zero: NULL (come MySQL)
                    ev_num_range(c, out, ev_as_num(&a) / y, "/");
                    return;
                }
                default: ev_null(out); return;
            }
        }
    }
    ev_null(out);
}

// la condizione è vera per la riga corrente? (NULL conta come falso)
bool eval_cond(ASTExpr* e, EvalCtx* c) {
    if (!e) return true;
    EvalVal v;
    eval_expr(e, c, &v);
    return ev_truth(&v) == 1;
}
