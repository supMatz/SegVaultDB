// Valutazione delle espressioni: variabili dell'utente e di sistema, sequenze, ricerca full-text, date, funzioni di
// MySQL, aggregati, eval_expr. Separato da executor.c (CR-M6); tipi condivisi in exec_int.h
#include "exec_int.h"

// ── valutazione ──

// nome della funzione SQL f uguale al letterale lit? Prima la lunghezza (costante) e il primo carattere, poi memcmp:
// le catene di centinaia di confronti per riga diventano quasi solo confronti fra interi (CR-M2)
#define FIS(lit) (flen == sizeof(lit) - 1 && f[0] == (lit)[0] && !memcmp(f, (lit), sizeof(lit) - 1))


static int utf8_chars(const char* s) {
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

// byte di inizio del carattere numero ci (0-based) nel testo s
static const char* utf8_at(const char* s, int ci) {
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
    out->null = false; out->is_num = out->is_int = false; out->is_dec = false;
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
                     Dec ud; out->is_dec = u->text && dec_parse(u->text, &ud); return; }   // @v = 0.10: resta esatto
    out->null = false; out->is_num = out->is_int = false; out->ci = false; out->is_dec = false;
    out->str = u->text ? u->text : "";
}

// variabili di sistema (@@x): i valori che il server MySQL di SegVault annuncia
const char* const SYSVARS[][2] = {
        { "version", "8.0.35-SegVault" }, { "version_comment", "SegVault" }, { "version_compile_os", "SegVault" },
        { "max_allowed_packet", "67108864" }, { "sql_mode", "" }, { "autocommit", "1" },
        { "character_set_client", "utf8mb4" }, { "character_set_connection", "utf8mb4" }, { "character_set_results", "utf8mb4" },
        { "character_set_server", "utf8mb4" }, { "character_set_database", "utf8mb4" }, { "collation_connection", "utf8mb4_general_ci" },
        { "collation_server", "utf8mb4_general_ci" }, { "collation_database", "utf8mb4_general_ci" }, { "wait_timeout", "28800" },
        { "interactive_timeout", "28800" }, { "lower_case_table_names", "1" }, { "transaction_isolation", "READ-COMMITTED" },
        { "tx_isolation", "READ-COMMITTED" }, { "transaction_read_only", "0" }, { "time_zone", "SYSTEM" }, { "system_time_zone", "UTC" },
        { "auto_increment_increment", "1" }, { "auto_increment_offset", "1" }, { "max_connections", "64" },
        { "default_storage_engine", "SegVault" }, { "storage_engine", "SegVault" }, { "sql_auto_is_null", "0" },
        { "sql_select_limit", "18446744073709551615" }, { "group_concat_max_len", "1024" }, { "max_sp_recursion_depth", "16" },
        { "hostname", "localhost" }, { "port", "3306" }, { "license", "MIT" }, { "warning_count", "0" }, { "error_count", "0" },
        { "foreign_key_checks", "ON" }, { "unique_checks", "ON" }, { "sql_safe_updates", "OFF" }, { "innodb_strict_mode", "ON" },
        { "explicit_defaults_for_timestamp", "ON" }, { "default_week_format", "0" }, { "div_precision_increment", "4" },
        // letti dall'intestazione dei dump di mysqldump e dagli strumenti (P3.13): SET @OLD_SQL_NOTES=@@SQL_NOTES, ...
        { "sql_notes", "1" }, { "sql_log_bin", "1" }, { "sql_quote_show_create", "1" }, { "sql_warnings", "0" },
        { "gtid_mode", "OFF" }, { "enforce_gtid_consistency", "OFF" }, { "log_bin", "0" }, { "net_read_timeout", "30" },
        { "net_write_timeout", "60" }, { "information_schema_stats_expiry", "86400" }, { "innodb_lock_wait_timeout", "50" },
        { NULL, NULL },
};
// sql_mode che descrive i controlli che il motore fa davvero (P4.5; prima ''): errori sui valori fuori tipo
// (STRICT_TRANS_TABLES: tutte le tabelle sono transazionali), mese o giorno 0 rifiutati ma '0000-00-00' accettato
// (NO_ZERO_IN_DATE senza NO_ZERO_DATE), divisione per zero = NULL, GROUP BY permissivo. Fuori dal protocollo
// MySQL || concatena (PIPES_AS_CONCAT). SET sql_mode è accettato ma non cambia questi controlli
bool executor_mysql_mode(void);
const char* sql_mode_value(void) {
    return executor_mysql_mode() ? "STRICT_TRANS_TABLES,NO_ZERO_IN_DATE" : "PIPES_AS_CONCAT,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE";
}
static const char* sysvar_value(const char* name) {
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
static void ev_unsigned(EvalCtx* c, EvalVal* out, uint64_t r) {
    if (r <= (uint64_t)INT64_MAX) { ev_int(out, (int64_t)r); return; }
    char b[24];
    snprintf(b, sizeof(b), "%llu", (unsigned long long)r);
    ev_set_text(c, out, b, strlen(b));
    out->is_num = true;
    out->is_dec = true;                 // intero senza segno oltre 2^63: esatto come decimale
    out->num = (double)r;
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

static bool tnorm_text(const char* sv, int kind, char* buf, size_t n);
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
    char db[64] = "", name[64];
    const char* dot = strchr(ref, '.');
    if (dot) { snprintf(db, sizeof(db), "%.*s", (int)(dot - ref) > 63 ? 63 : (int)(dot - ref), ref); snprintf(name, sizeof(name), "%.63s", dot + 1); }
    else {
        Database* d = x ? catalog_current_db(x->catalog) : NULL;
        if (!d) { snprintf(err, en, "No database selected"); return NULL; }
        sv_strlcpy(db, sizeof(db), d->name);
        snprintf(name, sizeof(name), "%.63s", ref);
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
    char key[160];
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
        char key[160];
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
static void tb_result(EvalCtx* c, EvalVal* out, TextBuf* t) {
    if (t->oom) { ctx_error(c, "%s", t->toolong ? "String result longer than 16 MB" : "Out of memory"); ev_null(out); }
    else ev_set_text(c, out, t->p ? t->p : "", t->n);
    svsb_free(t);
}

static void now_text(char* buf, size_t n, bool date_only) {
    time_t t = time(NULL);
    struct tm tmv;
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

// punteggio: somma di 1 + ln(occorrenze) per ogni parola trovata. BOOLEAN MODE: +parola obbligatoria,
// -parola esclusa, parola* prefisso, "frase esatta"; senza + basta una parola trovata
static double ft_score(const char* const* docs, int nd, char* q, bool boolean) {
    for (char* p = q; *p; p++) *p = (char)tolower((unsigned char)*p);
    double score = 0;
    bool any_req = false, matched = false;
    char* p = q;
    while (*p) {
        while (*p && !ft_wordch((unsigned char)*p) && *p != '"' && !(boolean && (*p == '+' || *p == '-'))) p++;
        if (!*p) break;
        char op = 0;
        if (boolean && (*p == '+' || *p == '-')) { op = *p++; while (*p == '~' || *p == '<' || *p == '>') p++; }
        int cnt;
        if (*p == '"') {                                    // frase
            char* b = ++p;
            while (*p && *p != '"') p++;
            cnt = ft_phrase(docs, nd, b, (size_t)(p - b)) ? 1 : 0;
            if (*p) p++;
        } else {
            char* b = p;
            while (*p && ft_wordch((unsigned char)*p)) p++;
            size_t wl = (size_t)(p - b);
            bool prefix = boolean && *p == '*';
            if (prefix) p++;
            if (!wl) continue;
            cnt = ft_count(docs, nd, b, wl, prefix);
        }
        if (op == '-') { if (cnt) return 0; continue; }
        if (op == '+') { any_req = true; if (!cnt) return 0; }
        if (cnt) { matched = true; score += 1.0 + log((double)cnt); }
    }
    if (!matched && !any_req) return 0;
    return round(score * 10000.0) / 10000.0;
}

// ultimo AUTO_INCREMENT generato da questo thread (LAST_INSERT_ID(); una connessione MySQL è un thread)


// ═════════════════════════════════════════════════════════════════
//  Funzioni di MySQL (stringhe, numeri, date, informazioni)
// ═════════════════════════════════════════════════════════════════

_Thread_local long long g_found_rows;
_Thread_local long long g_select_total;    // righe dell'ultima query prima di OFFSET / LIMIT     // FOUND_ROWS(): righe dell'ultima SELECT (senza LIMIT con SQL_CALC_FOUND_ROWS)
_Thread_local long long g_row_count = -1; // ROW_COUNT(): righe modificate dall'ultimo statement
static ExecNamedLockHook g_nlock_hook;                  // impostato una volta da db_init
void executor_set_named_lock_hook(ExecNamedLockHook h) { g_nlock_hook = h; }
#define NL_NONE (-2)
static _Thread_local int g_nl_preset = NL_NONE;
void executor_named_lock_preset(int r) { g_nl_preset = r; }

void executor_session_state(ExecSessionState* out) {
    out->last_insert_id = g_last_insert_id;
    out->found_rows = g_found_rows;
    out->row_count = g_row_count;
}
void executor_set_session_state(const ExecSessionState* in) {
    g_last_insert_id = in->last_insert_id;
    g_found_rows = in->found_rows;
    g_row_count = in->row_count;
}

// ── date ──

static long long days_from_civil(long long y, int m, int d) {
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(long long z, int* y, int* m, int* d) {
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    long long doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long yy = yoe + era * 400;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long long mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}

static int days_in_month(int y, int m) {
    static const int D[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 31;
    return D[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
}

// 'YYYY-MM-DD[ HH:MM[:SS[.f]]]', 'YYYY/MM/DD', 'YYYYMMDD[HHMMSS]', 'HH:MM:SS' (solo ora)
bool mydt_parse(const char* s, MyDT* t) {
    memset(t, 0, sizeof(*t));
    while (isspace((unsigned char)*s)) s++;
    int k = 0, y, mo, d;
    if (sscanf(s, "%d%*[-/.]%d%*[-/.]%d%n", &y, &mo, &d, &k) == 3 && k >= 8) {
        t->y = y; t->mo = mo; t->d = d; t->has_date = true;
        s += k;
    } else {
        int n = 0;
        while (isdigit((unsigned char)s[n])) n++;
        if (n == 8 || n == 14) {
            char b[16];
            memcpy(b, s, (size_t)n); b[n] = '\0';
            t->y = (b[0] - '0') * 1000 + (b[1] - '0') * 100 + (b[2] - '0') * 10 + (b[3] - '0');
            t->mo = (b[4] - '0') * 10 + (b[5] - '0');
            t->d = (b[6] - '0') * 10 + (b[7] - '0');
            t->has_date = true;
            if (n == 14) {
                t->h = (b[8] - '0') * 10 + (b[9] - '0'); t->mi = (b[10] - '0') * 10 + (b[11] - '0'); t->s = (b[12] - '0') * 10 + (b[13] - '0');
                t->has_time = true;
            }
            s += n;
        } else {
            int h, mi, sec = 0;
            if (sscanf(s, "%d:%d%n", &h, &mi, &k) == 2) {
                t->h = h; t->mi = mi; s += k;
                if (*s == ':') { if (sscanf(s + 1, "%d%n", &sec, &k) == 1) { t->s = sec; s += 1 + k; } }
                if (*s == '.') { s++; long us = 0; int dg = 0; while (isdigit((unsigned char)*s) && dg < 6) { us = us * 10 + (*s++ - '0'); dg++; } while (dg++ < 6) us *= 10; t->us = us; }
                t->has_time = true;
                return h >= -838 && h <= 838 && mi >= 0 && mi < 60 && t->s >= 0 && t->s < 60;
            }
            return false;
        }
    }
    if (*s == ' ' || *s == 'T') {
        int h, mi, sec = 0;
        if (sscanf(s + 1, "%d:%d%n", &h, &mi, &k) == 2) {
            s += 1 + k;
            if (*s == ':' && sscanf(s + 1, "%d%n", &sec, &k) == 1) s += 1 + k;
            t->h = h; t->mi = mi; t->s = sec; t->has_time = true;
            if (*s == '.') { s++; long us = 0; int dg = 0; while (isdigit((unsigned char)*s) && dg < 6) { us = us * 10 + (*s++ - '0'); dg++; } while (dg++ < 6) us *= 10; t->us = us; }
        }
    }
    if (t->y == 0 && t->mo == 0 && t->d == 0) return true;          // data zero di MySQL
    return t->mo >= 1 && t->mo <= 12 && t->d >= 1 && t->d <= days_in_month(t->y, t->mo) &&
           t->h >= 0 && t->h < 24 && t->mi >= 0 && t->mi < 60 && t->s >= 0 && t->s < 60;
}

static long long mydt_secs(const MyDT* t) {
    return days_from_civil(t->y, t->mo, t->d) * 86400LL + t->h * 3600LL + t->mi * 60LL + t->s;
}

static void mydt_from_secs(long long secs, MyDT* t) {
    long long days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400);
    long long rem = secs - days * 86400;
    civil_from_days(days, &t->y, &t->mo, &t->d);
    t->h = (int)(rem / 3600); t->mi = (int)(rem / 60 % 60); t->s = (int)(rem % 60);
    t->has_date = true;
}

static void mydt_text(const MyDT* t, bool with_time, char* out, size_t n) {
    if (!with_time) snprintf(out, n, "%04d-%02d-%02d", t->y, t->mo, t->d);
    else if (t->us) snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d.%06ld", t->y, t->mo, t->d, t->h, t->mi, t->s, t->us);
    else snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d", t->y, t->mo, t->d, t->h, t->mi, t->s);
}

// colonna DATE / DATETIME confrontata con una stringa costante: la costante nella forma della colonna, come la
// conversione di MySQL ('2024-02-01' = '2024-02-01 00:00:00' per un DATETIME, '2024-01-15 00:00:00' = '2024-01-15'
// per un DATE). Prima i due testi si confrontavano così com'erano: niente uguaglianze, bordi sbagliati con < e >.
// Riscrivere la costante vale anche per le ricerche con gli indici
void temporal_literal(const ASTExpr* col, ASTExpr* lit, BindCtx* b) {
    if (!col || !lit || col->type != EXPR_COLUMN || col->bound <= 0 || col->rt_const || lit->type != EXPR_STRING || !lit->str_val) return;
    const BindCtx* bb = b;
    for (int k = 0; k < col->outer && bb; k++) bb = bb->outer;
    int s = BOUND_SRC(col->bound), c = BOUND_COL(col->bound);
    if (!bb || s >= bb->nsrc || !bb->src[s].ts || c >= bb->src[s].ts->num_columns) return;
    DataType t = bb->src[s].ts->columns[c].type;
    if (t != SV_TYPE_DATE && t != SV_TYPE_DATETIME) return;
    MyDT d;
    if (!mydt_parse(lit->str_val, &d) || !d.has_date) return;
    char out[40];
    if (t == SV_TYPE_DATE) {
        if (d.has_time && (d.h || d.mi || d.s || d.us)) return;   // un orario vero: il confronto fra testi è già giusto
        mydt_text(&d, false, out, sizeof(out));
    } else {
        if (!d.has_time) { d.h = d.mi = d.s = 0; d.us = 0; d.has_time = true; }
        mydt_text(&d, true, out, sizeof(out));
    }
    if (!strcmp(out, lit->str_val)) return;
    char* nv = sv_strdup(out);
    if (!nv) return;
    free(lit->str_val);
    lit->str_val = nv;
}

// testo di una data nella forma di un DATE (kind 1) o DATETIME (2); false = non è una data (resta com'è)
static bool tnorm_text(const char* sv, int kind, char* buf, size_t n) {
    MyDT d;
    if (!mydt_parse(sv, &d) || !d.has_date) return false;
    if (kind == 1) {
        if (d.has_time && (d.h || d.mi || d.s || d.us)) return false;   // un orario vero: resta (viene dopo la mezzanotte)
        mydt_text(&d, false, buf, n);
    } else {
        if (!d.has_time) { d.h = d.mi = d.s = 0; d.us = 0; d.has_time = true; }
        mydt_text(&d, true, buf, n);
    }
    return true;
}

// tipo DATE / DATETIME di una colonna legata (0 = altro)
static DataType bound_temporal(const ASTExpr* col, const BindCtx* b) {
    if (!col || col->type != EXPR_COLUMN || col->bound <= 0 || col->rt_const) return 0;
    const BindCtx* bb = b;
    for (int k = 0; k < col->outer && bb; k++) bb = bb->outer;
    int s = BOUND_SRC(col->bound), c = BOUND_COL(col->bound);
    if (!bb || s >= bb->nsrc || !bb->src[s].ts || c >= bb->src[s].ts->num_columns) return 0;
    DataType t = bb->src[s].ts->columns[c].type;
    return t == SV_TYPE_DATE || t == SV_TYPE_DATETIME ? t : 0;
}

// CR-B10: colonna DATE / DATETIME confrontata con un'espressione calcolata (t = CURDATE(), t > DATE_SUB(...),
// d = t fra un DATE e un DATETIME): come temporal_literal ma a ogni valutazione, con __TNORM(espr, tipo) intorno
// all'altro operando (il DATE diventa DATETIME a mezzanotte, come in MySQL). Prima si confrontavano i testi:
// '2026-11-28 00:00:00' = '2026-11-28' era falso
void temporal_operand(ASTExpr* cmp, BindCtx* b) {
    for (int side = 0; side < 2; side++) {
        ASTExpr* col = side ? cmp->right : cmp->left;
        ASTExpr** other = side ? &cmp->left : &cmp->right;
        DataType t = bound_temporal(col, b);
        ASTExpr* o = *other;
        if (!t || !o || o->type == EXPR_STRING || o->type == EXPR_NULL || o->type == EXPR_INT || o->type == EXPR_FLOAT || o->param) continue;
        if (o->type == EXPR_FUNC && !strcmp(o->func, "__TNORM")) return;     // già fatto (piano rifatto, prepared)
        DataType ot = bound_temporal(o, b);
        if (o->type == EXPR_COLUMN && !(ot && ot != t)) continue;     // colonna dello stesso tipo o non di date: com'era
        if (ot == SV_TYPE_DATE && t == SV_TYPE_DATETIME) { /* d = t: il DATE diventa DATETIME */ }
        else if (ot == SV_TYPE_DATETIME && t == SV_TYPE_DATE) continue;   // lo fa il giro con i lati scambiati
        ASTExpr* w = sv_calloc(1, sizeof(ASTExpr));
        ASTExpr** args = w ? sv_calloc(2, sizeof(ASTExpr*)) : NULL;
        ASTExpr* k = args ? sv_calloc(1, sizeof(ASTExpr)) : NULL;
        if (!k) { free(args); free(w); return; }
        k->type = EXPR_INT;
        k->int_val = t == SV_TYPE_DATETIME ? 2 : 1;
        w->type = EXPR_FUNC;
        snprintf(w->func, sizeof(w->func), "__TNORM");
        w->args = args;
        w->nargs = 2;
        args[0] = o;
        args[1] = k;
        w->depth = o->depth + 1;
        *other = w;
        return;
    }
}

static void local_now(MyDT* t, bool utc) {
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    if (utc) gmtime_s(&tmv, &now); else localtime_s(&tmv, &now);
#else
    if (utc) gmtime_r(&now, &tmv); else localtime_r(&now, &tmv);
#endif
    memset(t, 0, sizeof(*t));
    t->y = tmv.tm_year + 1900; t->mo = tmv.tm_mon + 1; t->d = tmv.tm_mday;
    t->h = tmv.tm_hour; t->mi = tmv.tm_min; t->s = tmv.tm_sec;
    t->has_date = t->has_time = true;
}

// differenza fra l'ora locale e UTC in secondi (per UNIX_TIMESTAMP / FROM_UNIXTIME)
static long long tz_offset(time_t at) {
    struct tm l, g;
#ifdef _WIN32
    localtime_s(&l, &at); gmtime_s(&g, &at);
#else
    localtime_r(&at, &l); gmtime_r(&at, &g);
#endif
    long long dl = days_from_civil(l.tm_year + 1900, l.tm_mon + 1, l.tm_mday) * 86400LL + l.tm_hour * 3600 + l.tm_min * 60 + l.tm_sec;
    long long dg = days_from_civil(g.tm_year + 1900, g.tm_mon + 1, g.tm_mday) * 86400LL + g.tm_hour * 3600 + g.tm_min * 60 + g.tm_sec;
    return dl - dg;
}

static const char* const MONTH_NAMES[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                           "September", "October", "November", "December" };
static const char* const DAY_NAMES[] = { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };

static int weekday_mon0(const MyDT* t) {          // 0 = lunedì
    long long z = days_from_civil(t->y, t->mo, t->d);
    long long w = (z + 3) % 7;                    // 1970-01-01 era giovedì
    return (int)(w < 0 ? w + 7 : w);
}

static int day_of_year(const MyDT* t) { return (int)(days_from_civil(t->y, t->mo, t->d) - days_from_civil(t->y, 1, 1)) + 1; }

// WEEK(d, mode) di MySQL: modi 0..7 (primo giorno, intervallo 0-53 o 1-53, regola della prima settimana)
static int mysql_week(const MyDT* t, int mode, int* year_out) {
    bool monday_first = mode & 1;
    bool range1_53 = mode & 2;
    bool first_week_4days = (mode == 1 || mode == 3 || mode == 4 || mode == 6);
    if (mode == 4 || mode == 6) monday_first = false; else if (mode == 5 || mode == 7) monday_first = true;
    if (mode == 1 || mode == 3) monday_first = true;
    int y = t->y;
    long long day = days_from_civil(t->y, t->mo, t->d);
    long long jan1 = days_from_civil(y, 1, 1);
    int wd_jan1 = (int)(((jan1 + 3) % 7 + 7) % 7);                     // 0 = lunedì
    int first_day_off = monday_first ? wd_jan1 : (wd_jan1 + 1) % 7;    // giorni dall'inizio della settimana
    long long week_start;
    if (first_week_4days) week_start = first_day_off <= 3 ? jan1 - first_day_off : jan1 + (7 - first_day_off);
    else week_start = first_day_off == 0 ? jan1 : jan1 + (7 - first_day_off);
    int week;
    if (day < week_start) {
        if (!range1_53) { if (year_out) *year_out = y; return 0; }
        MyDT prev = { y - 1, 12, 31, 0, 0, 0, 0, true, false };
        return mysql_week(&prev, mode, year_out);
    }
    week = (int)((day - week_start) / 7) + 1;
    if (year_out) *year_out = y;
    if (range1_53 && week >= 52) {                                     // forse è la settimana 1 dell'anno dopo
        long long njan1 = days_from_civil(y + 1, 1, 1);
        int nwd = (int)(((njan1 + 3) % 7 + 7) % 7);
        int noff = monday_first ? nwd : (nwd + 1) % 7;
        long long nstart = first_week_4days ? (noff <= 3 ? njan1 - noff : njan1 + (7 - noff)) : (noff == 0 ? njan1 : njan1 + (7 - noff));
        if (day >= nstart) { if (year_out) *year_out = y + 1; return 1; }
    }
    return week;
}

static void date_format_into(const MyDT* t, const char* fmt, TextBuf* tb) {
    char b[64];
    for (const char* p = fmt; *p; p++) {
        if (*p != '%' || !p[1]) { tb_put(tb, p, 1); continue; }
        p++;
        b[0] = '\0';
        int h12 = t->h % 12 == 0 ? 12 : t->h % 12;
        switch (*p) {
            case 'Y': snprintf(b, sizeof(b), "%04d", t->y); break;
            case 'y': snprintf(b, sizeof(b), "%02d", t->y % 100); break;
            case 'm': snprintf(b, sizeof(b), "%02d", t->mo); break;
            case 'c': snprintf(b, sizeof(b), "%d", t->mo); break;
            case 'd': snprintf(b, sizeof(b), "%02d", t->d); break;
            case 'e': snprintf(b, sizeof(b), "%d", t->d); break;
            case 'D': snprintf(b, sizeof(b), "%d%s", t->d, (t->d % 100 >= 11 && t->d % 100 <= 13) ? "th" : t->d % 10 == 1 ? "st" : t->d % 10 == 2 ? "nd" : t->d % 10 == 3 ? "rd" : "th"); break;
            case 'H': snprintf(b, sizeof(b), "%02d", t->h); break;
            case 'k': snprintf(b, sizeof(b), "%d", t->h); break;
            case 'h': case 'I': snprintf(b, sizeof(b), "%02d", h12); break;
            case 'l': snprintf(b, sizeof(b), "%d", h12); break;
            case 'i': snprintf(b, sizeof(b), "%02d", t->mi); break;
            case 's': case 'S': snprintf(b, sizeof(b), "%02d", t->s); break;
            case 'f': snprintf(b, sizeof(b), "%06ld", t->us); break;
            case 'p': sv_strlcpy(b, sizeof(b), t->h < 12 ? "AM" : "PM"); break;
            case 'T': snprintf(b, sizeof(b), "%02d:%02d:%02d", t->h, t->mi, t->s); break;
            case 'r': snprintf(b, sizeof(b), "%02d:%02d:%02d %s", h12, t->mi, t->s, t->h < 12 ? "AM" : "PM"); break;
            case 'M': sv_strlcpy(b, sizeof(b), t->mo >= 1 && t->mo <= 12 ? MONTH_NAMES[t->mo - 1] : ""); break;
            case 'b': snprintf(b, sizeof(b), "%.3s", t->mo >= 1 && t->mo <= 12 ? MONTH_NAMES[t->mo - 1] : ""); break;
            case 'W': sv_strlcpy(b, sizeof(b), DAY_NAMES[weekday_mon0(t)]); break;
            case 'a': snprintf(b, sizeof(b), "%.3s", DAY_NAMES[weekday_mon0(t)]); break;
            case 'w': snprintf(b, sizeof(b), "%d", (weekday_mon0(t) + 1) % 7); break;
            case 'j': snprintf(b, sizeof(b), "%03d", day_of_year(t)); break;
            case 'U': snprintf(b, sizeof(b), "%02d", mysql_week(t, 0, NULL)); break;
            case 'u': snprintf(b, sizeof(b), "%02d", mysql_week(t, 1, NULL)); break;
            case 'V': snprintf(b, sizeof(b), "%02d", mysql_week(t, 2, NULL)); break;
            case 'v': snprintf(b, sizeof(b), "%02d", mysql_week(t, 3, NULL)); break;
            case 'X': { int yy; mysql_week(t, 2, &yy); snprintf(b, sizeof(b), "%04d", yy); break; }
            case 'x': { int yy; mysql_week(t, 3, &yy); snprintf(b, sizeof(b), "%04d", yy); break; }
            default: b[0] = *p; b[1] = '\0';
        }
        tb_put(tb, b, strlen(b));
    }
}

// STR_TO_DATE: i formati più usati; false se il testo non corrisponde
static bool str_to_date(const char* s, const char* fmt, MyDT* t) {
    memset(t, 0, sizeof(*t));
    bool pm = false, h12 = false;
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') {
            if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*s)) s++; continue; }
            if (*s != *p) return false;
            s++;
            continue;
        }
        p++;
        int v = 0, n = 0;
        int maxd = (*p == 'Y') ? 4 : (*p == 'f') ? 6 : (*p == 'j') ? 3 : 2;
        switch (*p) {
            case 'Y': case 'y': case 'm': case 'c': case 'd': case 'e': case 'H': case 'k': case 'h': case 'I': case 'l':
            case 'i': case 's': case 'S': case 'f': case 'j':
                while (n < maxd && isdigit((unsigned char)*s)) { v = v * 10 + (*s++ - '0'); n++; }
                if (!n) return false;
                if (*p == 'Y') t->y = v; else if (*p == 'y') t->y = v < 70 ? 2000 + v : 1900 + v;
                else if (*p == 'm' || *p == 'c') t->mo = v; else if (*p == 'd' || *p == 'e') t->d = v;
                else if (*p == 'H' || *p == 'k') t->h = v; else if (*p == 'i') t->mi = v; else if (*p == 's' || *p == 'S') t->s = v;
                else if (*p == 'f') { while (n++ < 6) v *= 10; t->us = v; }
                else if (*p == 'j') { MyDT x; mydt_from_secs((days_from_civil(t->y, 1, 1) + v - 1) * 86400LL, &x); t->mo = x.mo; t->d = x.d; }
                else { t->h = v; h12 = true; }
                break;
            case 'p':
                if (!strncasecmp(s, "PM", 2)) pm = true; else if (strncasecmp(s, "AM", 2)) return false;
                s += 2;
                break;
            case 'M': case 'b': {
                bool ok = false;
                for (int m = 0; m < 12 && !ok; m++) {
                    size_t l = *p == 'b' ? 3 : strlen(MONTH_NAMES[m]);
                    if (!strncasecmp(s, MONTH_NAMES[m], l)) { t->mo = m + 1; s += l; ok = true; }
                }
                if (!ok) return false;
                break;
            }
            case 'W': case 'a':
                while (isalpha((unsigned char)*s)) s++;
                break;
            case 'T': if (sscanf(s, "%d:%d:%d%n", &t->h, &t->mi, &t->s, &n) != 3) return false; s += n; break;
            case '%': if (*s++ != '%') return false; break;
            default: return false;
        }
    }
    if (h12) { if (t->h == 12) t->h = 0; if (pm) t->h += 12; }
    t->has_date = true;
    t->has_time = t->h || t->mi || t->s || strchr(fmt, 'H') || strchr(fmt, 'T') || strchr(fmt, 'i');
    return t->mo >= 0 && t->mo <= 12 && t->d >= 0 && t->d <= 31 && t->h < 24 && t->mi < 60 && t->s < 60;
}

// aggiunge un INTERVAL (unità di MySQL, anche composte come DAY_HOUR '1 2'); false = valore non valido
static bool mydt_add(MyDT* t, const char* unit, const char* val, int sign) {
    long long parts[5] = {0};
    int np = 0;
    const char* p = val;
    bool neg = false;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '-') { neg = true; p++; }
    while (*p && np < 5) {
        if (isdigit((unsigned char)*p)) {
            // oltre 10^12 nessuna unità resta dentro gli anni 0-9999: valore non valido (prima: overflow, UB)
            long long v = 0;
            while (isdigit((unsigned char)*p)) {
                if (v > 1000000000000LL) return false;
                v = v * 10 + (*p++ - '0');
            }
            parts[np++] = v;
        } else if (*p == '.' && !strcmp(unit, "SECOND")) {      // INTERVAL 1.5 SECOND
            p++;
            long us = 0; int dg = 0;
            while (isdigit((unsigned char)*p) && dg < 6) { us = us * 10 + (*p++ - '0'); dg++; }
            while (dg++ < 6) us *= 10;
            parts[np++] = us;
        } else p++;
    }
    if (np == 0) return false;
    long long sg = (neg ? -1 : 1) * sign;
    long long secs = 0, months = 0;
    #define LAST(k) (np >= (k) ? parts[np - (k)] : 0)
    if (!strcmp(unit, "MICROSECOND")) secs = 0;
    else if (!strcmp(unit, "SECOND")) secs = parts[0];
    else if (!strcmp(unit, "MINUTE")) secs = parts[0] * 60;
    else if (!strcmp(unit, "HOUR")) secs = parts[0] * 3600;
    else if (!strcmp(unit, "DAY")) secs = parts[0] * 86400;
    else if (!strcmp(unit, "WEEK")) secs = parts[0] * 7 * 86400;
    else if (!strcmp(unit, "MONTH")) months = parts[0];
    else if (!strcmp(unit, "QUARTER")) months = parts[0] * 3;
    else if (!strcmp(unit, "YEAR")) months = parts[0] * 12;
    else if (!strcmp(unit, "YEAR_MONTH")) months = LAST(2) * 12 + LAST(1);
    else if (!strcmp(unit, "DAY_HOUR")) secs = LAST(2) * 86400 + LAST(1) * 3600;
    else if (!strcmp(unit, "DAY_MINUTE")) secs = LAST(3) * 86400 + LAST(2) * 3600 + LAST(1) * 60;
    else if (!strcmp(unit, "DAY_SECOND")) secs = LAST(4) * 86400 + LAST(3) * 3600 + LAST(2) * 60 + LAST(1);
    else if (!strcmp(unit, "HOUR_MINUTE")) secs = LAST(2) * 3600 + LAST(1) * 60;
    else if (!strcmp(unit, "HOUR_SECOND")) secs = LAST(3) * 3600 + LAST(2) * 60 + LAST(1);
    else if (!strcmp(unit, "MINUTE_SECOND")) secs = LAST(2) * 60 + LAST(1);
    else return false;
    #undef LAST
    if (months) {
        long long total = (long long)t->y * 12 + (t->mo - 1) + sg * months;
        t->y = (int)(total >= 0 ? total / 12 : -((-total + 11) / 12));
        t->mo = (int)(total - (long long)t->y * 12) + 1;
        int dim = days_in_month(t->y, t->mo);
        if (t->d > dim) t->d = dim;                             // 31 gennaio + 1 mese = 28/29 febbraio
    }
    if (secs) {
        MyDT r;
        mydt_from_secs(mydt_secs(t) + sg * secs, &r);
        r.us = t->us; r.has_time = t->has_time;
        *t = r;
    }
    return t->y >= 0 && t->y <= 9999;
}

// ── hash e codifiche ──
static void md5_bytes(const uint8_t* msg, size_t len, uint8_t out[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const uint8_t R[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t* m = sv_calloc(total, 1);
    if (!m) { memset(out, 0, 16); return; }
    memcpy(m, msg, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) m[total - 8 + i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)m[off + i * 4] | (uint32_t)m[off + i * 4 + 1] << 8 | (uint32_t)m[off + i * 4 + 2] << 16 | (uint32_t)m[off + i * 4 + 3] << 24;
        uint32_t a = h0, b = h1, c = h2, d = h3;
        for (int i = 0; i < 64; i++) {
            uint32_t f; int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7 * i) % 16; }
            uint32_t tmp = d; d = c; c = b;
            uint32_t x = a + f + K[i] + w[g];
            b = b + ((x << R[i]) | (x >> (32 - R[i])));
            a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d;
    }
    free(m);
    uint32_t h[4] = { h0, h1, h2, h3 };
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(h[i] >> (8 * j));
}

static uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

static void hex_into(TextBuf* tb, const uint8_t* p, size_t n) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { char b[2] = { H[p[i] >> 4], H[p[i] & 15] }; tb_put(tb, b, 2); }
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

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

    // funzioni con argomenti (valutati qui, fino a 32)
    static const char* const MINE[] = {
        "LOCATE", "INSTR", "LPAD", "RPAD", "REPEAT", "SPACE", "FIELD", "FIND_IN_SET", "ELT", "SUBSTRING_INDEX", "ASCII", "ORD",
        "CHAR", "HEX", "UNHEX", "MD5", "SHA1", "SHA", "SHA2", "TO_BASE64", "FROM_BASE64", "QUOTE", "STRCMP", "FORMAT",
        "BIT_LENGTH", "OCTET_LENGTH", "CHARSET", "COLLATION", "REGEXP_LIKE", "REGEXP_REPLACE", "REGEXP_SUBSTR", "REGEXP_INSTR",
        "TRIM_EX", "BIN", "OCT", "CRC32", "INET_ATON", "INET_NTOA", "RAND", "EXP", "LN", "LOG", "LOG10", "LOG2", "TRUNCATE",
        "GREATEST", "LEAST", "RADIANS", "DEGREES", "SIN", "COS", "TAN", "COT", "ASIN", "ACOS", "ATAN", "ATAN2", "INTDIV",
        "DATE_FORMAT", "TIME_FORMAT", "STR_TO_DATE", "UNIX_TIMESTAMP", "FROM_UNIXTIME", "DATE", "TIME", "HOUR", "MINUTE",
        "SECOND", "MICROSECOND", "DAYOFWEEK", "DAYOFMONTH", "DAYOFYEAR", "WEEKDAY", "WEEK", "WEEKOFYEAR", "YEARWEEK",
        "QUARTER", "MONTHNAME", "DAYNAME", "LAST_DAY", "DATEDIFF", "TIMEDIFF", "TIMESTAMPDIFF", "DATE_ADD", "DATE_SUB",
        "ADDDATE", "SUBDATE", "__INTERVAL", "EXTRACT", "MAKEDATE", "MAKETIME", "TO_DAYS", "FROM_DAYS", "TO_SECONDS",
        "SEC_TO_TIME", "TIME_TO_SEC", "CONVERT_TZ", "CAST", "SLEEP", "GET_LOCK", "RELEASE_LOCK", "IS_FREE_LOCK",
        "IS_USED_LOCK", "ANY_VALUE", "ISNULL", "VALUES", "LAST_INSERT_ID", "CHAR_LENGTH_BYTES", "INSERT" };
    if (e->fmine == 0) {                                   // dipende solo dal nome: calcolato una volta per nodo
        bool mine = false;
        for (size_t i = 0; i < sizeof(MINE) / sizeof(MINE[0]) && !mine; i++) mine = !strcmp(f, MINE[i]);
        e->fmine = mine ? 1 : -1;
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
                   FIS("ANY_VALUE") || FIS("LAST_INSERT_ID") || FIS("QUOTE") || FIS("CAST");
    for (int i = 0; i < na; i++) {
        eval_expr(e->args[i], c, &a[i]);
        if (a[i].null && !null_ok) { ev_null(out); return true; }
    }
    #define S(i) ev_s(&a[i])
    #define N(i) ev_as_num(&a[i])
    #define I(i) ((long long)ev_as_num(&a[i]))
    char b[128];
    TextBuf tb = {0};

    if (FIS("ISNULL")) { ev_int(out, a[0].null ? 1 : 0); return true; }
    if (FIS("ANY_VALUE") || FIS("VALUES")) { if (a[0].null) ev_null(out); else ev_copy(out, &a[0]); return true; }
    if (FIS("LAST_INSERT_ID")) {                        // LAST_INSERT_ID(x): lo imposta e lo restituisce
        if (na == 1 && !a[0].null) g_last_insert_id = (int64_t)N(0);
        ev_int(out, g_last_insert_id);
        return true;
    }
    if (FIS("QUOTE")) {
        if (a[0].null) { ev_set_text(c, out, "NULL", 4); return true; }
        tb_put(&tb, "'", 1);
        for (const char* p = S(0); *p; p++) { if (*p == '\'' || *p == '\\') tb_put(&tb, "\\", 1); tb_put(&tb, p, 1); }
        tb_put(&tb, "'", 1);
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("LOCATE") || FIS("INSTR")) {         // LOCATE(sub, s [, pos]), INSTR(s, sub): posizione (1..), 0 = no
        const char* sub = FIS("INSTR") ? S(1) : S(0);
        const char* s = FIS("INSTR") ? S(0) : S(1);
        long long from = na > 2 ? I(2) : 1;
        if (from < 1) { ev_int(out, 0); return true; }
        const char* start = utf8_at(s, (int)(from - 1));
        const char* hit = NULL;
        size_t sl = strlen(sub);
        for (const char* p = start; *p && !hit; p++) if (!strncasecmp(p, sub, sl)) hit = p;
        if (!sl) hit = start;
        if (!hit) { ev_int(out, 0); return true; }
        int pos = 1;
        for (const char* p = s; p < hit; p++) if (((unsigned char)*p & 0xC0) != 0x80) pos++;
        ev_int(out, pos);
        return true;
    }
    if (FIS("LPAD") || FIS("RPAD")) {
        const char* s = S(0);
        long long len = I(1);
        const char* pad = S(2);
        int sl = utf8_len(s);
        if (len < 0) { ev_null(out); return true; }
        if (sl >= len) { const char* end = utf8_at(s, (int)len); ev_set_text(c, out, s, (size_t)(end - s)); return true; }
        if (!*pad) { ev_null(out); return true; }
        long long need = len - sl;
        TextBuf padb = {0};
        for (long long k = 0; k < need; ) {
            const char* p = pad;
            while (*p && k < need) { const char* q = utf8_at(p, 1); tb_put(&padb, p, (size_t)(q - p)); p = q; k++; }
        }
        if (f[0] == 'L') { tb_put(&tb, padb.p ? padb.p : "", padb.n); tb_put(&tb, s, strlen(s)); }
        else { tb_put(&tb, s, strlen(s)); tb_put(&tb, padb.p ? padb.p : "", padb.n); }
        free(padb.p);
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("INSERT")) {                               // INSERT(str, pos, len, new) come MySQL
        const char* s = S(0);
        int chars = utf8_chars(s);
        double dp = N(1), dl = N(2);
        if (dp < 1 || dp > chars) { ev_set_text(c, out, s, strlen(s)); return true; }   // posizione fuori: intatta
        int64_t pos = (int64_t)dp;
        int64_t len = dl < 0 || dl > chars ? chars : (int64_t)dl;                     // negativa o oltre: fino in fondo
        if (len > chars - pos + 1) len = chars - pos + 1;
        const char* b0 = utf8_at(s, (int)(pos - 1));
        const char* b1 = utf8_at(b0, (int)len);
        tb_put(&tb, s, (size_t)(b0 - s));
        tb_put(&tb, S(3), strlen(S(3)));
        tb_put(&tb, b1, strlen(b1));
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("REPEAT") || FIS("SPACE")) {
        bool sp = f[0] == 'S';
        long long n = sp ? I(0) : I(1);
        const char* s = sp ? " " : S(0);
        size_t l = strlen(s);
        if (n <= 0 || !l) { ev_set_text(c, out, "", 0); return true; }
        if ((size_t)n * l > SV_MAX_TEXT_BYTES) { ctx_error(c, "%s", "Result of REPEAT is too long"); ev_null(out); return true; }
        for (long long i = 0; i < n; i++) tb_put(&tb, s, l);
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("FIELD")) {                                  // FIELD(x, a, b, ...): posizione di x (0 = assente)
        if (a[0].null) { ev_int(out, 0); return true; }
        for (int i = 1; i < na; i++) if (!a[i].null && ev_cmp(&a[0], &a[i]) == 0) { ev_int(out, i); return true; }
        ev_int(out, 0);
        return true;
    }
    if (FIS("ELT")) {
        long long k = a[0].null ? 0 : I(0);
        if (k < 1 || k >= na || a[k].null) { ev_null(out); return true; }
        ev_copy(out, &a[k]);
        return true;
    }
    if (FIS("FIND_IN_SET")) {                            // FIND_IN_SET('b', 'a,b,c') = 2
        const char* x = S(0);
        const char* list = S(1);
        size_t xl = strlen(x);
        int pos = 1;
        for (const char* p = list; ; pos++) {
            const char* comma = strchr(p, ',');
            size_t l = comma ? (size_t)(comma - p) : strlen(p);
            if (l == xl && !strncasecmp(p, x, l)) { ev_int(out, *list ? pos : 0); return true; }
            if (!comma) break;
            p = comma + 1;
        }
        ev_int(out, 0);
        return true;
    }
    if (FIS("SUBSTRING_INDEX")) {                        // SUBSTRING_INDEX('a.b.c', '.', 2) = 'a.b'
        const char* s = S(0);
        const char* d = S(1);
        long long n = I(2);
        size_t dl = strlen(d), sl = strlen(s);
        if (!dl || n == 0) { ev_set_text(c, out, "", 0); return true; }
        if (n > 0) {
            const char* p = s;
            for (long long k = 0; k < n; k++) {
                const char* hit = strstr(p, d);
                if (!hit) { ev_set_text(c, out, s, sl); return true; }
                if (k == n - 1) { ev_set_text(c, out, s, (size_t)(hit - s)); return true; }
                p = hit + dl;
            }
        } else {
            long long want = -n, found = 0;
            for (size_t i = sl; i >= dl && i-- > 0; ) {
                if (i + dl <= sl && !strncmp(s + i, d, dl)) {
                    if (++found == want) { ev_set_text(c, out, s + i + dl, sl - i - dl); return true; }
                }
                if (i == 0) break;
            }
            ev_set_text(c, out, s, sl);
            return true;
        }
        ev_set_text(c, out, s, sl);
        return true;
    }
    if (FIS("ASCII")) { ev_int(out, (unsigned char)S(0)[0]); return true; }
    if (FIS("ORD")) {                                   // MySQL: i byte del primo carattere come numero (ORD('à') = 50080)
        const unsigned char* u = (const unsigned char*)S(0);
        int n = !u[0] ? 0 : u[0] < 0x80 ? 1 : u[0] >= 0xF0 ? 4 : u[0] >= 0xE0 ? 3 : u[0] >= 0xC0 ? 2 : 1;
        int64_t v = 0;
        for (int i = 0; i < n && u[i]; i++) v = v * 256 + u[i];
        ev_int(out, v);
        return true;
    }
    if (FIS("CHAR")) {                                   // byte veri, anche CHAR(0) (binesc.h)
        for (int i = 0; i < na; i++) if (!a[i].null) { long long v = I(i); char e2[2]; tb_put(&tb, e2, sv_bin_put((uint8_t)(v & 0xff), e2)); }
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("HEX")) {
        if (a[0].is_num) { snprintf(b, sizeof(b), "%llX", (unsigned long long)I(0)); ev_set_text(c, out, b, strlen(b)); return true; }
        const char* s = S(0);
        static const char H[] = "0123456789ABCDEF";
        for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
            unsigned char by = *p;
            if (by == SV_BIN_ESC && (p[1] == 0x80 || p[1] == 0x81)) { by = p[1] == 0x80 ? 0 : SV_BIN_ESC; p++; }   // byte vero
            char h[2] = { H[by >> 4], H[by & 15] };
            tb_put(&tb, h, 2);
        }
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("UNHEX")) {
        const char* s = S(0);
        size_t l = strlen(s);
        if (l % 2) { ev_null(out); return true; }
        for (size_t i = 0; i < l; i += 2) {
            int hi = isdigit((unsigned char)s[i]) ? s[i] - '0' : isxdigit((unsigned char)s[i]) ? (tolower((unsigned char)s[i]) - 'a' + 10) : -1;
            int lo = isdigit((unsigned char)s[i + 1]) ? s[i + 1] - '0' : isxdigit((unsigned char)s[i + 1]) ? (tolower((unsigned char)s[i + 1]) - 'a' + 10) : -1;
            if (hi < 0 || lo < 0) { free(tb.p); ev_null(out); return true; }
            char e2[2];
            tb_put(&tb, e2, sv_bin_put((uint8_t)(hi * 16 + lo), e2));
        }
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("MD5") || FIS("SHA1") || FIS("SHA") || FIS("SHA2")) {
        const char* s0 = S(0);
        size_t sl0 = strlen(s0);
        char* s = sv_malloc(sl0 + 1);                              // i byte veri (binesc.h)
        if (!s) { ev_null(out); return true; }
        size_t sl = sv_bin_decode(s0, sl0, s);
        uint8_t h[32];
        size_t hl;
        if (f[0] == 'M') { md5_bytes((const uint8_t*)s, sl, h); hl = 16; }
        else if (FIS("SHA2")) {
            long long bits = I(1);
            if (bits != 256 && bits != 0) { free(s); ev_null(out); return true; }
            auth_sha256(s, sl, h); hl = 32;
        } else { auth_sha1(s, sl, h); hl = 20; }
        free(s);
        hex_into(&tb, h, hl);
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("CRC32")) {
        const char* s0 = S(0);
        size_t l0 = strlen(s0);
        char* s = sv_malloc(l0 + 1);
        if (!s) { ev_null(out); return true; }
        ev_int(out, crc32_bytes((const uint8_t*)s, sv_bin_decode(s0, l0, s)));
        free(s);
        return true;
    }
    if (FIS("TO_BASE64")) {
        const char* s0 = S(0);
        size_t l0 = strlen(s0);
        unsigned char* s = sv_malloc(l0 + 1);
        if (!s) { ev_null(out); return true; }
        size_t l = sv_bin_decode(s0, l0, (char*)s);
        for (size_t i = 0; i < l; i += 3) {
            uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < l ? (uint32_t)s[i + 1] << 8 : 0) | (i + 2 < l ? s[i + 2] : 0);
            char q[4] = { B64[v >> 18], B64[(v >> 12) & 63], i + 1 < l ? B64[(v >> 6) & 63] : '=', i + 2 < l ? B64[v & 63] : '=' };
            tb_put(&tb, q, 4);
        }
        free(s);
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("FROM_BASE64")) {
        const char* s = S(0);
        uint32_t acc = 0;
        int bits = 0;
        for (const char* p = s; *p; p++) {
            const char* k = strchr(B64, *p);
            if (*p == '=' || isspace((unsigned char)*p)) continue;
            if (!k || !*p) { free(tb.p); ev_null(out); return true; }
            acc = acc << 6 | (uint32_t)(k - B64);
            bits += 6;
            if (bits >= 8) { bits -= 8; char e2[2]; tb_put(&tb, e2, sv_bin_put((uint8_t)((acc >> bits) & 0xff), e2)); }
        }
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("STRCMP")) { int r = strcmp(S(0), S(1)); ev_int(out, r < 0 ? -1 : r > 0); return true; }
    if (FIS("FORMAT")) {                                 // FORMAT(1234567.891, 2) = '1,234,567.89'
        long long d = I(1);
        if (d < 0) d = 0;
        if (d > 30) d = 30;
        // arrotondamento decimale, a metà lontano dallo zero come MySQL: con printf su un double FORMAT(0.5, 0) = '0',
        // FORMAT(2.5, 0) = '2', FORMAT(1.005, 2) = '1.00' (MySQL: 1, 3, 1.01)
        char num[DEC_LIMBS * 9 + 80];
        Dec dx, dr;
        bool okd = ev_get_dec(&a[0], &dx);
        if (!okd) { char tmp[64]; snprintf(tmp, sizeof(tmp), "%.15g", N(0)); okd = dec_parse(tmp, &dx); }
        if (okd && dec_round(&dx, (int)d, &dr)) dec_format(&dr, num, sizeof(num));
        else snprintf(num, sizeof(num), "%.*f", (int)d, N(0));
        char* dot = strchr(num, '.');
        size_t il = dot ? (size_t)(dot - num) : strlen(num);
        size_t start = num[0] == '-' ? 1 : 0;
        if (start) tb_put(&tb, "-", 1);
        for (size_t i = start; i < il; i++) {
            tb_put(&tb, &num[i], 1);
            size_t left = il - i - 1;
            if (left && left % 3 == 0) tb_put(&tb, ",", 1);
        }
        if (dot) tb_put(&tb, dot, strlen(dot));
        tb_result(c, out, &tb);
        return true;
    }
    if (FIS("BIT_LENGTH")) { ev_int(out, (int64_t)sv_bin_len(S(0)) * 8); return true; }
    if (FIS("OCTET_LENGTH")) { ev_int(out, (int64_t)sv_bin_len(S(0))); return true; }
    if (FIS("CHARSET")) { ev_set_text(c, out, "utf8mb4", 7); return true; }
    if (FIS("COLLATION")) { ev_set_text(c, out, "utf8mb4_general_ci", 18); return true; }
    if (FIS("BIN") || FIS("OCT")) {
        unsigned long long v = (unsigned long long)I(0);
        int base = f[0] == 'B' ? 2 : 8;
        char tmp[70];
        int k = 0;
        do { tmp[k++] = (char)('0' + (int)(v % (unsigned)base)); v /= (unsigned)base; } while (v && k < 69);
        for (int i = 0; i < k; i++) b[i] = tmp[k - 1 - i];
        b[k] = '\0';
        ev_set_text(c, out, b, (size_t)k);
        return true;
    }
    if (FIS("INET_ATON")) {
        unsigned x[4];
        if (sscanf(S(0), "%u.%u.%u.%u", &x[0], &x[1], &x[2], &x[3]) != 4 || x[0] > 255 || x[1] > 255 || x[2] > 255 || x[3] > 255) { ev_null(out); return true; }
        ev_int(out, (int64_t)x[0] << 24 | x[1] << 16 | x[2] << 8 | x[3]);
        return true;
    }
    if (FIS("INET_NTOA")) {
        long long v = I(0);
        if (v < 0 || v > 4294967295LL) { ev_null(out); return true; }
        snprintf(b, sizeof(b), "%lld.%lld.%lld.%lld", v >> 24 & 255, v >> 16 & 255, v >> 8 & 255, v & 255);
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("TRIM_EX")) {                               // TRIM(LEADING|TRAILING|BOTH x FROM s)
        const char* s = S(0);
        const char* r = S(1);
        const char* mode = S(2);
        size_t rl = strlen(r), sl = strlen(s);
        const char* p = s;
        const char* end = s + sl;
        if (rl && strcmp(mode, "TRAILING")) while ((size_t)(end - p) >= rl && !strncmp(p, r, rl)) p += rl;
        if (rl && strcmp(mode, "LEADING")) while ((size_t)(end - p) >= rl && !strncmp(end - rl, r, rl)) end -= rl;
        ev_set_text(c, out, p, (size_t)(end - p));
        return true;
    }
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
    // numeri
    if (FIS("RAND")) { srand((unsigned)I(0)); ev_num(out, (double)rand() / ((double)RAND_MAX + 1.0)); return true; }
    if (FIS("INTDIV")) {                               // a DIV b: esatto per interi e decimali (AUD-3: prima un double)
        if (a[0].is_int && a[1].is_int) {
            if (a[1].inum == 0) { ev_null(out); return true; }
            if (a[0].inum == INT64_MIN && a[1].inum == -1) { ctx_error(c, "%s", "BIGINT value is out of range in 'DIV'"); ev_null(out); return true; }
            ev_int(out, a[0].inum / a[1].inum);
            return true;
        }
        Dec dx, dy, dq;
        if (ev_dec_pair(&a[0], &a[1], &dx, &dy)) {
            int64_t iv;
            if (dec_is_zero(&dy)) { ev_null(out); return true; }
            if (!dec_intdiv(&dx, &dy, &dq) || !dec_to_i64(&dq, &iv)) { ctx_error(c, "%s", "BIGINT value is out of range in 'DIV'"); ev_null(out); return true; }
            ev_int(out, iv);
            return true;
        }
        double y = N(1);
        if (y == 0) { ev_null(out); return true; }
        ev_int(out, (int64_t)(N(0) / y));
        return true;
    }
    if (FIS("GREATEST") || FIS("LEAST")) {
        bool g = f[0] == 'G';
        int best = 0;
        for (int i = 1; i < na; i++) { int r = ev_cmp(&a[i], &a[best]); if (g ? r > 0 : r < 0) best = i; }
        ev_copy(out, &a[best]);
        return true;
    }
    if (FIS("TRUNCATE")) {
        long long d = I(1);
        if (a[0].is_dec) {                                        // decimale: esatto, con d cifre (P1.9)
            Dec xd, r;
            int dd = d > DEC_MAX_SCALE ? DEC_MAX_SCALE : d < -60 ? -60 : (int)d;
            if (ev_get_dec(&a[0], &xd) && dec_trunc(&xd, dd, &r)) { ev_dec(out, &r); return true; }
        }
        double x = N(0), p = pow(10.0, (double)d);
        double r = x >= 0 ? floor(x * p) / p : ceil(x * p) / p;
        if (d <= 0 && fabs(r) < 9e18) ev_int(out, (int64_t)r); else ev_num(out, r);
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
    if (FIS("LOG")) {                                    // LOG(x) = ln, LOG(b, x)
        if (na == 1) { if (N(0) <= 0) ev_null(out); else ev_num(out, log(N(0))); return true; }
        if (N(0) <= 0 || N(0) == 1 || N(1) <= 0) { ev_null(out); return true; }
        ev_num(out, log(N(1)) / log(N(0)));
        return true;
    }
    if (FIS("ATAN") || FIS("ATAN2")) { ev_num(out, na == 2 ? atan2(N(0), N(1)) : atan(N(0))); return true; }
    // CAST(x AS tipo)
    if (FIS("CAST")) {
        if (a[0].null) { ev_null(out); return true; }
        const char* ty = S(1);
        if (!strncmp(ty, "SIGNED", 6) || !strncmp(ty, "UNSIGNED", 8) || !strncmp(ty, "INT", 3) || !strcmp(ty, "YEAR")) {
            bool uns = !strncmp(ty, "UNSIGNED", 8);
            int64_t x;
            if (a[0].is_int) x = a[0].inum;
            else if (a[0].is_num) {
                double v = N(0);
                if (uns && v >= 9223372036854775808.0) { ev_unsigned(c, out, v >= 18446744073709551615.0 ? UINT64_MAX : (uint64_t)v); return true; }
                v = v < 0 ? ceil(v - 0.5) : floor(v + 0.5);
                x = v >= 9223372036854775807.0 ? INT64_MAX : v <= -9223372036854775808.0 ? INT64_MIN : (int64_t)v;
            } else {                                            // testo: come MySQL, la parte intera iniziale
                const char* t = S(0);
                while (*t == ' ') t++;
                if (uns && *t != '-') { ev_unsigned(c, out, (uint64_t)strtoull(t, NULL, 10)); return true; }
                x = (int64_t)strtoll(t, NULL, 10);
            }
            // UNSIGNED come MySQL: un negativo vale modulo 2^64 (CAST(-1 AS UNSIGNED) = 18446744073709551615)
            if (uns) ev_unsigned(c, out, (uint64_t)x); else ev_int(out, x);
            return true;
        }
        if (!strncmp(ty, "DECIMAL", 7) || !strncmp(ty, "NUMERIC", 7)) {
            int p = 10, sc = 0;
            sscanf(ty, "%*[A-Z] ( %d , %d", &p, &sc);
            sscanf(ty, "%*[A-Z](%d,%d", &p, &sc);
            // dal valore esatto: interi, decimali e testo numerico (AUD-3: prima dal double, 1e+35 al posto di 35 cifre)
            Dec cx, cr;
            if (sc > DEC_MAX_SCALE) sc = DEC_MAX_SCALE;
            if (sc < 0) sc = 0;
            if ((ev_get_dec(&a[0], &cx) || (!a[0].is_num && dec_parse(S(0), &cx))) && dec_round(&cx, sc, &cr)) {
                ev_dec(out, &cr);
                return true;
            }
            char buf[120];
            snprintf(buf, sizeof(buf), "%.17g", N(0));
            char rnd[160];
            bool exact = decimal_round(buf, sc, rnd, sizeof(rnd));
            if (exact) ev_set_text(c, out, rnd, strlen(rnd)); else ev_num(out, N(0));
            out->is_num = true;
            out->is_dec = exact;
            out->num = N(0);
            return true;
        }
        if (!strcmp(ty, "DOUBLE") || !strcmp(ty, "FLOAT") || !strcmp(ty, "REAL")) { ev_num(out, N(0)); return true; }
        if (!strcmp(ty, "DATE") || !strcmp(ty, "DATETIME") || !strncmp(ty, "DATETIME(", 9) || !strcmp(ty, "TIME")) {
            MyDT t;
            if (!mydt_parse(S(0), &t)) { ev_null(out); return true; }
            if (!strcmp(ty, "TIME")) snprintf(b, sizeof(b), "%02d:%02d:%02d", t.h, t.mi, t.s);
            else mydt_text(&t, strcmp(ty, "DATE") != 0, b, sizeof(b));
            ev_set_text(c, out, b, strlen(b));
            return true;
        }
        if (!strcmp(ty, "JSON")) {                          // come MySQL: testo JSON valido, in forma normalizzata
            if (a[0].is_num) { ev_set_text(c, out, S(0), strlen(S(0))); return true; }
            if (!sj_valid(S(0))) { ctx_error(c, "%s", "Invalid JSON text in argument 1 to function cast_as_json"); ev_null(out); return true; }
            char* nj = sj_normalize(S(0), strlen(S(0)));
            if (!nj) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
            ev_set_text(c, out, nj, strlen(nj));
            free(nj);
            return true;
        }
        // CHAR[(n)], BINARY, NCHAR: testo
        const char* s = S(0);
        int n = -1;
        if (sscanf(ty, "%*[A-Z](%d)", &n) == 1 && n >= 0) { const char* end = utf8_at(s, n); ev_set_text(c, out, s, (size_t)(end - s)); return true; }
        ev_set_text(c, out, s, strlen(s));
        return true;
    }
    // date
    if (FIS("UNIX_TIMESTAMP")) {
        MyDT t;
        if (!mydt_parse(S(0), &t) || !t.has_date) { ev_int(out, 0); return true; }
        long long local = mydt_secs(&t);
        ev_int(out, local - tz_offset((time_t)local));
        return true;
    }
    if (FIS("FROM_UNIXTIME")) {
        long long secs = I(0);
        MyDT t;
        mydt_from_secs(secs + tz_offset((time_t)secs), &t);
        t.has_time = true;
        if (na > 1) { date_format_into(&t, S(1), &tb); tb_result(c, out, &tb); return true; }
        mydt_text(&t, true, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("STR_TO_DATE")) {
        MyDT t;
        if (!str_to_date(S(0), S(1), &t)) { ev_null(out); return true; }
        mydt_text(&t, t.has_time, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("SEC_TO_TIME")) {
        long long v = I(0);
        bool neg = v < 0;
        if (neg) v = -v;
        snprintf(b, sizeof(b), "%s%02lld:%02lld:%02lld", neg ? "-" : "", v / 3600, v / 60 % 60, v % 60);
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("MAKEDATE")) {
        long long y = I(0), doy = I(1);
        if (doy < 1) { ev_null(out); return true; }
        MyDT t;
        mydt_from_secs((days_from_civil(y, 1, 1) + doy - 1) * 86400LL, &t);
        mydt_text(&t, false, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("MAKETIME")) { snprintf(b, sizeof(b), "%02lld:%02lld:%02lld", I(0), I(1), I(2)); ev_set_text(c, out, b, strlen(b)); return true; }
    if (FIS("FROM_DAYS")) {
        MyDT t;
        mydt_from_secs((I(0) - 719528) * 86400LL, &t);
        mydt_text(&t, false, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("CONVERT_TZ")) { ev_copy(out, &a[0]); return true; }   // fusi orari: niente tabelle, il valore resta
    if (FIS("__INTERVAL")) { ctx_error(c, "%s", "INTERVAL can only be used with DATE_ADD / DATE_SUB or + / -"); ev_null(out); return true; }
    if (FIS("DATE_ADD") || FIS("DATE_SUB") || FIS("ADDDATE") || FIS("SUBDATE")) {
        int sign = (FIS("DATE_SUB") || FIS("SUBDATE")) ? -1 : 1;
        MyDT t;
        if (!mydt_parse(S(0), &t) || !t.has_date) { ev_null(out); return true; }
        const char* unit = "DAY";
        EvalVal iv;
        const char* amount;
        ASTExpr* ie = e->args[1];
        if (ie->type == EXPR_FUNC && !strcmp(ie->func, "__INTERVAL")) {
            eval_expr(ie->args[0], c, &iv);
            if (iv.null) { ev_null(out); return true; }
            amount = ev_s(&iv);
            unit = ie->args[1]->str_val;
        } else amount = S(1);                                  // ADDDATE(d, n): giorni
        char amt[64];
        sv_strlcpy(amt, sizeof(amt), amount);
        bool date_only = !t.has_time && (!strcmp(unit, "DAY") || !strcmp(unit, "WEEK") || !strcmp(unit, "MONTH") ||
                                         !strcmp(unit, "QUARTER") || !strcmp(unit, "YEAR") || !strcmp(unit, "YEAR_MONTH"));
        if (!mydt_add(&t, unit, amt, sign)) { ev_null(out); return true; }
        mydt_text(&t, !date_only, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("DATEDIFF")) {
        MyDT x, y;
        if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
        ev_int(out, days_from_civil(x.y, x.mo, x.d) - days_from_civil(y.y, y.mo, y.d));
        return true;
    }
    if (FIS("TIMEDIFF")) {
        MyDT x, y;
        if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
        long long d = (x.has_date ? mydt_secs(&x) : x.h * 3600LL + x.mi * 60 + x.s) - (y.has_date ? mydt_secs(&y) : y.h * 3600LL + y.mi * 60 + y.s);
        bool neg = d < 0;
        if (neg) d = -d;
        snprintf(b, sizeof(b), "%s%02lld:%02lld:%02lld", neg ? "-" : "", d / 3600, d / 60 % 60, d % 60);
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (FIS("TIMESTAMPDIFF")) {                          // (a, b, unità) dopo il parser
        MyDT x, y;
        if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
        const char* u = S(2);
        long long sx = mydt_secs(&x), sy = mydt_secs(&y);
        if (!strcmp(u, "MONTH") || !strcmp(u, "QUARTER") || !strcmp(u, "YEAR")) {
            long long m = ((long long)y.y * 12 + y.mo) - ((long long)x.y * 12 + x.mo);
            // mese incompleto: non conta
            long long rest_y = (long long)y.d * 86400 + y.h * 3600 + y.mi * 60 + y.s, rest_x = (long long)x.d * 86400 + x.h * 3600 + x.mi * 60 + x.s;
            if (m > 0 && rest_y < rest_x) m--;
            else if (m < 0 && rest_y > rest_x) m++;
            ev_int(out, !strcmp(u, "MONTH") ? m : !strcmp(u, "QUARTER") ? m / 3 : m / 12);
            return true;
        }
        long long d = sy - sx;
        long long div = !strcmp(u, "SECOND") ? 1 : !strcmp(u, "MINUTE") ? 60 : !strcmp(u, "HOUR") ? 3600 : !strcmp(u, "DAY") ? 86400 :
                        !strcmp(u, "WEEK") ? 604800 : !strcmp(u, "MICROSECOND") ? 0 : -1;
        if (div < 0) { ctx_error(c, "Unknown unit %s in TIMESTAMPDIFF", u); ev_null(out); return true; }
        ev_int(out, div == 0 ? d * 1000000 : d / div);
        return true;
    }
    if (FIS("SLEEP")) {
        double s = N(0);
        bool interrupted = false;
        if (s > 0) {
            long ms = (long)(s * 1000);
            if (ms > 60000) ms = 60000;
            // a fette di 50 ms: KILL QUERY e --timeout la interrompono (prima no: SLEEP(60) su molte righe teneva il
            // motore per ore). Come MySQL, una SLEEP interrotta vale 1
            while (ms > 0) {
                if (sv_cancel_now()) { interrupted = true; break; }
                long d = ms < 50 ? ms : 50;
#ifdef _WIN32
                sv_win_sleep((unsigned long)d);
#else
                struct timespec ts = { 0, d * 1000000L };
                nanosleep(&ts, NULL);
#endif
                ms -= d;
            }
        }
        if (interrupted) { ctx_error(c, "%s", "Query cancelled"); ev_null(out); return true; }
        ev_int(out, 0);
        return true;
    }
    if (FIS("GET_LOCK") || FIS("RELEASE_LOCK") || FIS("IS_FREE_LOCK") || FIS("IS_USED_LOCK")) {
        // lock con nome della sessione (AUD-8: prima sempre 1 / NULL, nessuna mutua esclusione). Dentro una query
        // GET_LOCK non aspetta (aspettare con il motore preso fermerebbe chi deve rilasciare): l'attesa con timeout
        // la fa db_api per SELECT GET_LOCK(nome, secondi), e qui arriva il risultato già deciso
        int op = FIS("GET_LOCK") ? 0 : FIS("RELEASE_LOCK") ? 1 : FIS("IS_FREE_LOCK") ? 2 : 3;
        long long r;
        if (op == 0 && g_nl_preset != NL_NONE) { r = g_nl_preset; g_nl_preset = NL_NONE; }
        else r = g_nlock_hook ? g_nlock_hook(op, S(0)) : (op == 3 ? -1 : 1);
        if (r < 0) ev_null(out); else ev_int(out, r);
        return true;
    }
    if (FIS("TIME_TO_SEC")) {
        MyDT t;
        if (!mydt_parse(S(0), &t)) { ev_null(out); return true; }
        ev_int(out, t.h * 3600LL + t.mi * 60 + t.s);
        return true;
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

// GROUP_CONCAT: argomenti = valori, chiavi di ORDER BY, separatore; col_name = "#gc nv no flags"
typedef struct { char* text; EvalVal* keys; int nk; const char* flags; } GcItem;
static int gc_cmp(const void* x, const void* y) {
    const GcItem* a = x;
    const GcItem* b = y;
    for (int k = 0; k < a->nk; k++) {
        int r;
        if (a->keys[k].null || b->keys[k].null) r = a->keys[k].null - b->keys[k].null;
        else r = ev_cmp(&a->keys[k], &b->keys[k]);
        if (r) return a->flags[k] == 'D' ? -r : r;
    }
    return 0;
}

static void eval_group_concat(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    int nv = 1, no = 0;
    char flags[40] = "";
    sscanf(e->col_name, "#gc %d %d %39s", &nv, &no, flags);
    const char* sep = e->args[e->nargs - 1]->str_val ? e->args[e->nargs - 1]->str_val : ",";
    Tuple** saved = c->cur;
    GcItem* items = sv_calloc((size_t)(c->ngrp > 0 ? c->ngrp : 1), sizeof(GcItem));
    EvalVal* keys = no ? sv_calloc((size_t)(c->ngrp > 0 ? c->ngrp : 1) * (size_t)no, sizeof(EvalVal)) : NULL;
    int n = 0;
    StrMap seen = {0};
    bool oom = !items || (no && !keys);
    for (int k = 0; k < c->ngrp && !oom; k++) {
        c->cur = c->grp[k];
        TextBuf tb = {0};
        bool null = false;
        for (int i = 0; i < nv && !null; i++) {
            EvalVal v;
            eval_expr(e->args[i], c, &v);
            if (v.null) null = true; else { const char* s = ev_s(&v); tb_put(&tb, s, strlen(s)); }
        }
        if (null) { free(tb.p); continue; }                    // una riga con un NULL non conta (come MySQL)
        tb_put(&tb, "", 1);
        if (tb.oom) { free(tb.p); oom = true; break; }
        if (e->agg_distinct) {
            char key[KEY_BUF];
            key_text(key, sizeof(key), tb.p);
            SMSlot* sl = sm_slot(&seen, key, true);
            if (!sl) { free(tb.p); oom = true; break; }
            if (sl->val >= 0) { free(tb.p); continue; }
            sl->val = 1;
        }
        items[n].text = tb.p;
        items[n].nk = no;
        items[n].flags = flags;
        items[n].keys = keys ? &keys[(size_t)n * (size_t)no] : NULL;
        for (int j = 0; j < no; j++) {
            EvalVal* kv = &items[n].keys[j];
            eval_expr(e->args[nv + j], c, kv);
            if (!kv->null && !kv->is_num) {                    // il testo punta alla riga: copia
                char* dup = sv_strdup(ev_s(kv));
                if (!dup) { oom = true; break; }
                kv->str = dup;
            }
        }
        n++;
    }
    c->cur = saved;
    sm_free(&seen);
    if (!oom && no) qsort(items, (size_t)n, sizeof(GcItem), gc_cmp);
    TextBuf res = {0};
    size_t limit = 1024 * 1024;                                // group_concat_max_len (MySQL: 1024; qui più generoso)
    for (int i = 0; i < n && !oom; i++) {
        if (i) tb_put(&res, sep, strlen(sep));
        tb_put(&res, items[i].text, strlen(items[i].text));
        if (res.n > limit) { res.n = limit; break; }
    }
    for (int i = 0; i < n; i++) {
        free(items[i].text);
        for (int j = 0; j < no; j++) if (!items[i].keys[j].null && !items[i].keys[j].is_num) free((char*)items[i].keys[j].str);
    }
    free(items);
    free(keys);
    if (oom) { free(res.p); ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); ev_null(out); return; }
    if (n == 0) { free(res.p); ev_null(out); return; }
    tb_result(c, out, &res);
}

// valore SQL come testo JSON: numeri così come sono, NULL -> null, oggetti / array JSON così come sono, testo tra virgolette
static char* json_of(const EvalVal* v) {
    if (v->null) return sv_strdup("null");
    const char* s = ev_s(v);
    if (v->is_num) return sv_strdup(s);
    if ((*s == '{' || *s == '[') && sj_valid(s)) return sv_strdup(s);
    return sj_quote(s);
}

// funzioni JSON di modifica / ricerca e funzioni di testo e date di PostgreSQL / MySQL
static bool eval_more(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    bool jmod = FIS("JSON_SET") || FIS("JSON_INSERT") || FIS("JSON_REPLACE") || FIS("JSON_REMOVE") ||
                FIS("JSON_ARRAY_APPEND") || FIS("JSON_ARRAY_INSERT");
    if (jmod) {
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
    if (!strncmp(f, "JSON_", 5)) {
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
    static const char* const MORE[] = { "INITCAP", "SPLIT_PART", "TRANSLATE", "CHR", "CONV", "SOUNDEX", "OVERLAY", "DATE_TRUNC",
                                        "DATE_PART", "STARTS_WITH", "REGEXP_COUNT", "MAKE_SET", "EXPORT_SET" };
    bool mine = false;
    for (size_t i = 0; i < sizeof(MORE) / sizeof(MORE[0]) && !mine; i++) mine = f[0] == MORE[i][0] && !strcmp(f, MORE[i]);
    if (!mine) return false;
    int na = e->nargs < 8 ? e->nargs : 8;
    EvalVal a[8];
    for (int i = 0; i < na; i++) eval_expr(e->args[i], c, &a[i]);
    if (FIS("MAKE_SET")) {                             // MAKE_SET(bit, s1, s2, ...): le stringhe dei bit accesi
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
    for (int i = 0; i < na; i++) if (a[i].null) { ev_null(out); return true; }
    char b[256];
    if (FIS("INITCAP")) {                              // iniziali maiuscole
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
    if (FIS("SPLIT_PART")) {                           // n-esimo pezzo (da 1; negativo: dalla fine)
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
    if (FIS("TRANSLATE")) {                            // caratteri di from sostituiti da quelli di to (tolti se to è più corto)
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
    if (FIS("CONV")) {                                 // CONV(n, da_base, a_base), basi 2..36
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
    if (FIS("SOUNDEX")) {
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
    if (FIS("OVERLAY")) {                              // OVERLAY(s PLACING r FROM n [FOR m])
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
    if (FIS("STARTS_WITH")) {
        const char* x = ev_s(&a[0]);
        char* y = sv_strdup(ev_s(&a[1]));
        ev_int(out, y && !strncmp(x, y, strlen(y)));
        free(y);
        return true;
    }
    if (FIS("REGEXP_COUNT")) {                         // occorrenze del modello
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
    if (FIS("EXPORT_SET")) {                           // EXPORT_SET(bit, on, off [, sep [, n]])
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

    // MATCH(colonne) AGAINST('parole'): punteggio di pertinenza (0 = nessuna corrispondenza)
    if (FIS("MATCH_AGAINST")) {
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
        double sc = oom ? 0 : ft_score((const char* const*)docs, nc, qs, m.is_int && m.inum == 1);
        for (int i = 0; docs && i < nc; i++) free(docs[i]);
        free(docs);
        free(qs);
        ev_num(out, sc);
        return;
    }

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
        if (db) ev_set_text(c, out, db->name, strlen(db->name)); else ev_null(out);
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
        if (a[0].is_int && a[1].is_int) {
            if (a[1].inum == 0) { ev_null(out); return; }
            if (a[1].inum == -1) { ev_int(out, 0); return; }
            ev_int(out, a[0].inum % a[1].inum);
            return;
        }
        Dec ndy;
        if (ev_dec_pair(&a[0], &a[1], &ndx, &ndy)) {                 // come l'operatore %
            if (dec_is_zero(&ndy) || !dec_mod(&ndx, &ndy, &ndr)) { ev_null(out); return; }
            ev_dec(out, &ndr);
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

// aggregati statistici, bit a bit, booleani e JSON
static bool eval_agg_extra(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    const char* f = e->func;
    const size_t flen = strlen(f);                       // per FIS: confronti per lunghezza prima (CR-M2)
    bool stat = !strncmp(f, "STD", 3) || !strncmp(f, "VAR", 3);
    bool bit = !strncmp(f, "BIT_", 4);
    bool boo = !strncmp(f, "BOOL_", 5) || FIS("EVERY");
    bool jarr = FIS("JSON_ARRAYAGG"), jobj = FIS("JSON_OBJECTAGG");
    if (!stat && !bit && !boo && !jarr && !jobj) return false;
    Tuple** saved = c->cur;
    int64_t n = 0;
    double mean = 0, m2 = 0;                                   // Welford: media e somma dei quadrati degli scarti
    uint64_t acc = FIS("BIT_AND") ? UINT64_MAX : 0;
    int truth = -1;
    TextBuf tb = {0};
    if (jarr || jobj) tb_put(&tb, jarr ? "[" : "{", 1);
    StrMap seen = {0};
    for (int k = 0; k < c->ngrp && !c->err[0]; k++) {
        c->cur = c->grp[k];
        EvalVal v;
        eval_expr(e->args[0], c, &v);
        if (jarr || jobj) {
            EvalVal val;
            if (jobj) {
                if (v.null) { ctx_error(c, "%s", "JSON_OBJECTAGG key is NULL"); break; }
                eval_expr(e->args[1], c, &val);
                char* q = sj_quote(ev_s(&v));
                if (n) tb_put(&tb, ", ", 2);
                if (q) { tb_put(&tb, q, strlen(q)); free(q); }
                tb_put(&tb, ": ", 2);
            } else {
                ev_copy(&val, &v);
                if (n) tb_put(&tb, ", ", 2);
            }
            if (val.null) tb_put(&tb, "null", 4);
            else {
                const char* sv = ev_s(&val);
                if (val.is_num || (sj_valid(sv) && (*sv == '{' || *sv == '['))) tb_put(&tb, sv, strlen(sv));
                else { char* q = sj_quote(sv); if (q) { tb_put(&tb, q, strlen(q)); free(q); } }
            }
            n++;
            continue;
        }
        if (v.null) continue;
        if (e->agg_distinct) {
            char key[KEY_BUF];
            if (v.is_num) snprintf(key, sizeof(key), "n%.17g", ev_as_num(&v));
            else { key[0] = 's'; key_text(key + 1, sizeof(key) - 1, ev_s(&v)); }
            SMSlot* sl = sm_slot(&seen, key, true);
            if (!sl || sl->val >= 0) continue;
            sl->val = 1;
        }
        n++;
        if (stat) {
            double x = ev_as_num(&v), d = x - mean;
            mean += d / (double)n;
            m2 += d * (x - mean);
        } else if (bit) {
            uint64_t x = bit_operand(&v);
            if (FIS("BIT_AND")) acc &= x; else if (FIS("BIT_OR")) acc |= x; else acc ^= x;
        } else {
            int t = ev_truth(&v);
            if (truth < 0) truth = t;
            else if (FIS("BOOL_OR")) truth = truth || t;
            else truth = truth && t;
        }
    }
    c->cur = saved;
    sm_free(&seen);
    if (jarr || jobj) {
        tb_put(&tb, jarr ? "]" : "}", 1);
        if (n == 0) { free(tb.p); ev_null(out); return true; }
        tb_result(c, out, &tb);
        return true;
    }
    if (bit) { ev_unsigned(c, out, n || (!FIS("BIT_AND")) ? acc : UINT64_MAX); return true; }
    if (boo) { if (truth < 0) ev_null(out); else ev_int(out, truth); return true; }
    // varianza / deviazione: _POP (e STD, STDDEV, VARIANCE come MySQL) divide per n, _SAMP per n - 1
    bool samp = strstr(f, "SAMP") != NULL;
    if (n == 0 || (samp && n < 2)) { ev_null(out); return true; }
    double var = m2 / (double)(samp ? n - 1 : n);
    ev_num(out, !strncmp(f, "VAR", 3) ? var : sqrt(var));
    return true;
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

int agg_kind(const char* f) {
    return !strcmp(f, "COUNT") ? AGG_COUNT : !strcmp(f, "SUM") ? AGG_SUM : !strcmp(f, "AVG") ? AGG_AVG
         : !strcmp(f, "MIN") ? AGG_MIN : !strcmp(f, "MAX") ? AGG_MAX : AGG_OTHER;
}
void agg_acc_init(AggAcc* a, const ASTExpr* e) {
    memset(a, 0, sizeof(*a));
    a->all_int = true;
    a->dec_ok = true;
    a->kind = !strcmp(e->func, "GROUP_CONCAT") ? AGG_GCONCAT : agg_kind(e->func);
    dec_from_i64(0, &a->dsum);
}
void agg_acc_free(AggAcc* a) {
    if (a->seen) { sm_free(a->seen); free(a->seen); a->seen = NULL; }
    svsb_free(&a->gc);
}
// P1.14: aggregato calcolabile riga per riga con un accumulatore: COUNT / SUM / AVG / MIN / MAX (anche DISTINCT;
// COUNT(DISTINCT a, b, ...)), GROUP_CONCAT senza ORDER BY. Gli argomenti li controlla chi chiama
bool agg_streamable(const ASTExpr* e) {
    if (!strcmp(e->func, "GROUP_CONCAT")) {
        int nv = 1, no = 0;
        if (sscanf(e->col_name, "#gc %d %d", &nv, &no) < 2) return false;
        return no == 0 && nv >= 1 && e->nargs == nv + 1;
    }
    int k = agg_kind(e->func);
    if (k == AGG_OTHER) return false;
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
        if (nv == 1) {                                           // un valore (il caso comune): niente testo temporaneo
            eval_expr(e->args[0], c, &v);
            if (v.null) return true;
            const char* s1 = ev_s(&v);
            if (e->agg_distinct) {
                char key[KEY_BUF];
                key_text(key, sizeof(key), s1);
                bool dup = false;
                if (!acc_seen(a, key, &dup, c)) return false;
                if (dup) return true;
            }
            if (a->gc_any) tb_put(&a->gc, sep, strlen(sep));
            tb_put(&a->gc, s1, strlen(s1));
            a->gc_any = true;
            size_t lim1 = 1024 * 1024;
            if (!a->gc.oom && a->gc.n > lim1) { a->gc.n = lim1; a->gc.p[lim1] = '\0'; a->gc_full = true; }
            if (a->gc.oom) { ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); return false; }
            return true;
        }
        TextBuf tb = {0};
        for (int i = 0; i < nv; i++) {
            eval_expr(e->args[i], c, &v);
            if (v.null) { free(tb.p); return true; }            // una riga con un NULL non conta (come MySQL)
            const char* s = ev_s(&v);
            tb_put(&tb, s, strlen(s));
        }
        tb_put(&tb, "", 1);
        if (tb.oom) { free(tb.p); ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); return false; }
        if (e->agg_distinct) {
            char key[KEY_BUF];
            key_text(key, sizeof(key), tb.p);
            bool dup = false;
            if (!acc_seen(a, key, &dup, c)) { free(tb.p); return false; }
            if (dup) { free(tb.p); return true; }
        }
        if (a->gc_any) tb_put(&a->gc, sep, strlen(sep));
        tb_put(&a->gc, tb.p, strlen(tb.p));
        free(tb.p);
        a->gc_any = true;
        size_t limit = 1024 * 1024;                              // come eval_group_concat
        if (!a->gc.oom && a->gc.n > limit) { a->gc.n = limit; a->gc.p[limit] = '\0'; a->gc_full = true; }
        if (a->gc.oom) { ctx_error(c, "%s", "Out of memory in GROUP_CONCAT"); return false; }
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
    if (v->is_num || !mm) {
        double d = ev_as_num(v);
        a->sum += d;
        if (a->dec_ok && !mm) {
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
            a->best.inum = keep.inum; a->best.num = keep.num; a->best.ci = keep.ci;
        }
        a->have_best = true;
    }
    return true;
}
static void agg_acc_final(const AggAcc* a, EvalVal* out) {
    if (a->kind == AGG_GCONCAT) {                                // il testo resta dell'accumulatore (chi lo usa lo copia)
        if (!a->gc_any) { ev_null(out); return; }
        out->null = false; out->is_num = out->is_int = false; out->is_dec = false;
        out->str = a->gc.p ? a->gc.p : "";
        return;
    }
    if (a->kind == AGG_COUNT) { ev_int(out, a->count); return; }
    if (a->count == 0) { ev_null(out); return; }                 // SUM/AVG/MIN/MAX di nessun valore = NULL
    if (a->kind == AGG_SUM) {
        if (a->all_int && !a->overflow) ev_int(out, a->isum);
        else if (a->any_dec && a->dec_ok) ev_dec(out, &a->dsum);   // SUM di DECIMAL: esatto, con la scala della colonna
        else ev_num(out, a->sum);
        return;
    }
    if (a->kind == AGG_AVG) {
        Dec cnt, q, ds = a->dsum;
        dec_from_i64(a->count, &cnt);
        // DECIMAL e anche interi: AVG(int) = DECIMAL con scala 4 in MySQL (7.3333, non 7.33333333333333)
        if ((a->any_dec || (a->all_int && !a->overflow)) && a->dec_ok && dec_div(&ds, &cnt, a->max_scale + DEC_DIV_INC, &q)) { ev_dec(out, &q); return; }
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
        agg_acc_final(gagg_acc(c->gaggs, c->win_row, e->agg_slot - 1), out);
        return;
    }
    if (!c->grp) { ctx_error(c, "%s", "Aggregate used outside of a group"); ev_null(out); return; }
    if (!strcmp(e->func, "GROUP_CONCAT")) { eval_group_concat(e, c, out); return; }
    if (eval_agg_extra(e, c, out)) return;
    bool count_star = e->nargs == 0;
    if (count_star) { ev_int(out, c->ngrp); return; }

    Tuple** saved = c->cur;
    AggAcc acc;
    agg_acc_init(&acc, e);
    EvalVal v;
    StrMap seen = {0};
    for (int k = 0; k < c->ngrp; k++) {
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
    agg_acc_final(&acc, out);
}

void eval_expr(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    out->ci = false;                       // lo imposta solo la lettura di una colonna _ci (e chi la copia)
    if (!e) { ev_null(out); return; }
    switch (e->type) {
        case EXPR_NULL:   ev_null(out); return;
        case EXPR_INT:    ev_int(out, e->int_val); return;
        case EXPR_FLOAT:  if (e->col_name[0]) ev_dec_text(out, e->col_name, false); else ev_num(out, e->float_val); return;
        case EXPR_STRING: out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->str = e->str_val ? e->str_val : ""; return;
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
                    Dec dx, dy, dr;
                    if (ev_dec_pair(&a, &b, &dx, &dy)) {
                        if (dec_is_zero(&dy) || !dec_mod(&dx, &dy, &dr)) { ev_null(out); return; }
                        ev_dec(out, &dr);
                        return;
                    }
                    if (a.is_int && b.is_int) {
                        if (b.inum == 0) { ev_null(out); return; }
                        ev_int(out, b.inum == -1 ? 0 : a.inum % b.inum);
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
