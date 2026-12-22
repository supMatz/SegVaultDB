/*
SCOPO: lock per statement e per riga: tabelle, righe, chiavi primarie di più colonne, valori UNIQUE oltre la chiave.
       Diviso da db_api.c (CR-M6); tipi e funzioni comuni in db_int.h.
*/
#include "db_int.h"

// ── lock delle tabelle per statement (transazioni concorrenti, vedi locks.h) ──

int g_lock_wait_ms = 30000;
static bool g_row_locks_on = true;        // P1.18: lock per riga (db_set_row_locks: false = solo tabelle)
void db_set_row_locks(bool on) { g_row_locks_on = on; }
void db_set_lock_wait_timeout(int ms) { g_lock_wait_ms = ms > 0 ? ms : 30000; }

_Thread_local void (*g_wait_leave)(void*);
_Thread_local void (*g_wait_enter)(void*);
_Thread_local void* g_wait_ud;

void db_set_lock_wait_hooks(void (*leave)(void* ud), void (*enter)(void* ud), void* ud) {
    g_wait_leave = leave;
    g_wait_enter = enter;
    g_wait_ud = ud;
}

// attesa senza polling: fuori dal motore (e dal turno del server) finché un lock viene rilasciato o una
// sessione esce; al massimo 200 ms per ricontrollare tempo scaduto e annullamento
static void wait_lock_change(unsigned long long seq, double deadline) {
    if (g_wait_leave) g_wait_leave(g_wait_ud);
    double left = deadline - get_time_ms();
    int ms = left > 200 ? 200 : left < 1 ? 1 : (int)left;
    lk_wait_change(seq, ms);
    if (g_wait_enter) g_wait_enter(g_wait_ud);
}


static void ls_add(LockSet* ls, int db, const char* name, uint8_t mode) {
    char low[SV_MAX_NAME_LEN];
    size_t l = strlen(name);
    if (l >= sizeof(low)) l = sizeof(low) - 1;
    for (size_t i = 0; i < l; i++) low[i] = (char)tolower((unsigned char)name[i]);
    low[l] = '\0';
    for (int i = 0; i < ls->n; i++)
        if (ls->r[i].db == db && !strcmp(ls->r[i].table, low)) { if (mode > ls->r[i].mode) ls->r[i].mode = mode; return; }
    if (ls->n >= MAX_STMT_LOCKS) { ls->overflow = true; return; }
    ls->r[ls->n].db = db;
    memcpy(ls->r[ls->n].table, low, l + 1);
    ls->r[ls->n].mode = mode;
    ls->n++;
}

static uint8_t ls_mode(const LockSet* ls, int db, const char* name) {
    for (int i = 0; i < ls->n; i++) if (ls->r[i].db == db && !strcasecmp(ls->r[i].table, name)) return ls->r[i].mode;
    return 0;
}

static void ls_scan_text(LockSet* ls, int dbi, const char* sql, uint8_t mode, int depth);

// una tabella (o vista, o procedura) con quello che può toccare: trigger, chiavi esterne, definizioni
static void ls_name(LockSet* ls, int dbi, const char* name, uint8_t mode, int depth) {
    if (dbi < 0 || dbi >= engine_state_default()->catalog->num_databases || depth > 8 || !name[0]) return;
    Database* d = &engine_state_default()->catalog->databases[dbi];
    for (int t = 0; t < d->num_tables; t++) {
        if (strcasecmp(d->tables[t]->name, name)) continue;
        if (ls_mode(ls, dbi, name) >= mode) return;            // già visto (anche nei cicli di riferimenti)
        ls_add(ls, dbi, name, mode);
        if (mode != LK_X) return;
        for (int g = 0; g < d->num_triggers; g++)               // i trigger possono scrivere ovunque
            if (!strcasecmp(d->triggers[g].table_name, name)) ls_scan_text(ls, dbi, d->triggers[g].body, LK_X, depth + 1);
        const TableSchema* ts = d->tables[t];
        for (int c = 0; c < ts->num_constraints; c++)           // tabelle riferite: controllate (lettura)
            if (ts->constraints[c].kind == CONS_FOREIGN) ls_name(ls, dbi, ts->constraints[c].ref_table, LK_S, depth + 1);
        for (int u = 0; u < d->num_tables; u++)                 // tabelle che la riferiscono: CASCADE / SET NULL
            for (int c = 0; c < d->tables[u]->num_constraints; c++)
                if (d->tables[u]->constraints[c].kind == CONS_FOREIGN && !strcasecmp(d->tables[u]->constraints[c].ref_table, name))
                    ls_name(ls, dbi, d->tables[u]->name, LK_X, depth + 1);
        return;
    }
    for (int v = 0; v < d->num_views; v++)
        if (!strcasecmp(d->views[v].name, name)) { ls_scan_text(ls, dbi, d->views[v].definition, mode, depth + 1); return; }
    for (int r = 0; r < d->num_routines; r++)
        if (!strcasecmp(d->routines[r].name, name)) { ls_scan_text(ls, dbi, d->routines[r].body, LK_X, depth + 1); return; }
    if (name[0] == '\x1e')                                    // P4.1: il corpo di un evento (CALL interna del pianificatore)
        for (int e = 0; e < d->num_events; e++)
            if (!strcasecmp(d->events[e].name, name + 1)) { ls_scan_text(ls, dbi, d->events[e].body, LK_X, depth + 1); return; }
}

static int db_index_of(const char* name) {
    for (int i = 0; i < engine_state_default()->catalog->num_databases; i++) if (!strcasecmp(engine_state_default()->catalog->databases[i].name, name)) return i;
    return -1;
}

// ogni parola del testo che è il nome di una tabella / vista / procedura (sovrastima: sempre sicura)
static void ls_scan_tokens(LockSet* ls, int dbi, const TokenList* tl, uint8_t mode, int depth) {
    for (int i = 0; tl && i < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_STRING || t->type == TOK_INTEGER || t->type == TOK_FLOAT || !t->text || !t->text[0]) continue;
        if (t->text[0] == '\x1e') { ls_name(ls, dbi, t->text, LK_X, depth); continue; }   // evento (P4.1)
        if (!isalpha((unsigned char)t->text[0]) && t->text[0] != '_' && (unsigned char)t->text[0] < 0x80) continue;
        if (i + 2 < tl->count && tl->tokens[i + 1].type == TOK_DOT && tl->tokens[i + 2].text) {   // db.tabella
            int q = db_index_of(t->text);
            if (q >= 0) { ls_name(ls, q, tl->tokens[i + 2].text, mode, depth); i += 2; continue; }
        }
        ls_name(ls, dbi, t->text, mode, depth);
    }
}

static void ls_scan_text(LockSet* ls, int dbi, const char* sql, uint8_t mode, int depth) {
    if (!sql || !sql[0] || depth > 8) return;
    TokenList* tl = lexer_tokenize(sql);
    ls_scan_tokens(ls, dbi, tl, mode, depth);
    if (tl) lexer_free(tl);
}

// 0 = nessun lock (controllo delle transazioni, USE), 1 = lettura, 2 = scrittura, 3 = schema / manutenzione
int stmt_lock_kind(const ASTNode* st) {
    switch (st->type) {
    case NODE_BEGIN: case NODE_COMMIT: case NODE_ROLLBACK: case NODE_SAVEPOINT: case NODE_ROLLBACK_TO: case NODE_USE: case NODE_SET:
        return 0;
    case NODE_SELECT: case NODE_SHOW: case NODE_DESCRIBE: case NODE_EXPLAIN:
        return 1;
    case NODE_INSERT: case NODE_UPDATE: case NODE_DELETE: case NODE_CALL: case NODE_LOAD_DATA:
        return 2;
    default:
        return 3;
    }
}

// CALL di una procedura che crea tabelle TEMPORARY (anche in quelle che chiama): cambia lo schema
static bool call_changes_schema(const ASTNode* st, int dbi) {
    if (st->type != NODE_CALL || dbi < 0 || dbi >= engine_state_default()->catalog->num_databases) return false;
    const Database* d = &engine_state_default()->catalog->databases[dbi];
    for (int r = 0; r < d->num_routines; r++)
        for (const char* p = d->routines[r].body; *p; p++)
            if ((*p == 'T' || *p == 't') && !strncasecmp(p, "TEMPORARY", 9)) return true;
    for (int e = 0; e < d->num_events; e++)
        for (const char* p = d->events[e].body; *p; p++)
            if ((*p == 'T' || *p == 't') && !strncasecmp(p, "TEMPORARY", 9)) return true;
    return false;
}

// lock di uno statement: le tabelle del suo testo, più il lock globale (S per tutti, X per lo schema)
// ── lock per riga (P1.18) ──
// Una scrittura semplice non prende tutta la tabella (X) ma un lock d'intenzione (IX, compatibile con gli altri IX)
// più un lock X per ogni riga che tocca, deciso prima di eseguire come i lock delle tabelle:
//   UPDATE t SET ... WHERE pk = v [OR pk = w ...]  (anche IN (...) e AND con altre condizioni)
//   DELETE FROM t WHERE pk = v ...
//   INSERT INTO t ... VALUES (...)   (le chiavi esplicite; AUTO_INCREMENT generato: nessuna riga da bloccare)
// Solo su una tabella senza trigger e senza chiavi esterne (né sue né che la riferiscono: nella LockSet
// ci sarebbero altre tabelle), con chiave primaria di una colonna intera o di testo, e senza toccare valori UNIQUE
// che un'altra transazione potrebbe voler reinserire (UPDATE di colonne UNIQUE, DELETE con UNIQUE oltre la chiave
// primaria): così una riga rimessa da un ROLLBACK non può mai scontrarsi con una confermata nel frattempo.
// Tutto il resto resta col lock X della tabella. Due transazioni che toccano righe diverse lavorano insieme;
// sulla stessa riga la seconda aspetta (o deadlock, 1213).

// testo canonico della chiave: lo stesso per ogni forma con cui il motore troverebbe la riga; false = non si sa
static bool row_key_text(const Column* col, const ASTExpr* v, char* out, size_t n) {
    if (!v) return false;
    bool ints = col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT;
    bool text = col->type == SV_TYPE_VARCHAR || col->type == SV_TYPE_CHAR || col->type == SV_TYPE_TEXT;
    if (ints) {
        long long x;
        if (v->type == EXPR_INT) x = v->int_val;
        else if (v->type == EXPR_UNARY && v->op == OP_NEG && v->left && v->left->type == EXPR_INT) x = -v->left->int_val;
        else if (v->type == EXPR_STRING && v->str_val && v->str_val[0]) {
            char* end;
            errno = 0;
            x = strtoll(v->str_val, &end, 10);
            if (*end || errno) return false;                   // '5.0', '5 ', '05x': come li confronta il motore? non si sa
        } else return false;
        snprintf(out, n, "i%lld", x);
        return true;
    }
    if (text && v->type == EXPR_STRING && v->str_val) {
        // collation _ci (u8_ci_hash, come u8_ci_cmp) e spazi finali tolti: due forme della stessa riga danno lo stesso
        // lock; due righe diverse con lo stesso hash si aspettano soltanto (mai il contrario)
        size_t l = strlen(v->str_val);
        while (l && v->str_val[l - 1] == ' ') l--;
        char* t = sv_malloc(l + 1);
        if (!t) return false;
        memcpy(t, v->str_val, l);
        t[l] = '\0';
        snprintf(out, n, "s%016llx", (unsigned long long)u8_ci_hash(t));
        free(t);
        return true;
    }
    return false;
}

// la stessa chiave di row_key_text dal testo di una cella del risultato (SKIP LOCKED)
static bool row_key_of_value(const Column* col, const char* v, char* out, size_t n) {
    if (!v) return false;
    if (col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT) {
        char* end;
        errno = 0;
        long long x = strtoll(v, &end, 10);
        if (!v[0] || *end || errno) return false;
        snprintf(out, n, "i%lld", x);
        return true;
    }
    if (col->type == SV_TYPE_VARCHAR || col->type == SV_TYPE_CHAR || col->type == SV_TYPE_TEXT) {
        size_t l = strlen(v);
        while (l && v[l - 1] == ' ') l--;
        char* t = sv_malloc(l + 1);
        if (!t) return false;
        memcpy(t, v, l);
        t[l] = '\0';
        snprintf(out, n, "s%016llx", (unsigned long long)u8_ci_hash(t));
        free(t);
        return true;
    }
    return false;
}

static bool row_is_pk(const ASTExpr* c, const char* pk, const char* table) {
    return c && c->type == EXPR_COLUMN && !strcasecmp(c->col_name, pk) && (!c->table_name[0] || !strcasecmp(c->table_name, table));
}

// chiavi della condizione: -1 = può toccare righe qualsiasi
static int row_where_keys(const ASTExpr* e, const Column* pkc, const char* table, char (*keys)[24], int n) {
    if (!e || e->type != EXPR_BINARY) return -1;
    if (e->op == OP_OR) {
        int a = row_where_keys(e->left, pkc, table, keys, n);
        return a < 0 ? -1 : row_where_keys(e->right, pkc, table, keys, a);
    }
    if (e->op == OP_AND) {
        int a = row_where_keys(e->left, pkc, table, keys, n);
        return a >= 0 ? a : row_where_keys(e->right, pkc, table, keys, n);
    }
    if (e->op != OP_EQ || n >= ROW_LOCK_MAX) return -1;
    const ASTExpr* c = e->left, *v = e->right;
    if (!row_is_pk(c, pkc->name, table)) { c = e->right; v = e->left; }
    if (!row_is_pk(c, pkc->name, table) || !row_key_text(pkc, v, keys[n], sizeof(keys[n]))) return -1;
    return n + 1;
}

static bool col_is_unique(const TableSchema* ts, int ci) {
    if (ts->columns[ci].primary_key || ts->columns[ci].unique) return true;
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE) continue;
        for (int j = 0; j < c->ncols; j++) if (c->cols[j] == ci) return true;
    }
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        if (!strcasecmp(ix->col_name, ts->columns[ci].name)) return true;
        for (int j = 0; j < ix->ncols; j++) if (!strcasecmp(ix->cols[j], ts->columns[ci].name)) return true;
    }
    return false;
}

// vincoli di unicità oltre alla chiave primaria (colonna pk)
static bool table_has_other_unique(const TableSchema* ts, int pk) {
    for (int c = 0; c < ts->num_columns; c++) if (c != pk && col_is_unique(ts, c)) return true;
    for (int k = 0; k < ts->num_constraints; k++)               // UNIQUE di più colonne che comprende la chiave
        if (ts->constraints[k].kind == CONS_UNIQUE && ts->constraints[k].ncols > 1) return true;
    for (int k = 0; k < ts->num_indexes; k++) if (ts->indexes[k].unique && ts->indexes[k].ncols > 1) return true;
    return false;
}

// ── chiavi primarie di più colonne (P1.18) ──
// La chiave di una riga è l'hash dei testi canonici delle sue colonne (row_key_text), nell'ordine della chiave
// primaria: stesso valore per ogni forma con cui il motore troverebbe la riga. Una collisione fa solo aspettare
static void row_key_combine(char parts[][24], int np, char* out, size_t n) {
    unsigned long long h = 1469598103934665603ULL;           // FNV-1a
    for (int i = 0; i < np; i++) {
        for (const char* p = parts[i]; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
        h ^= 0x1e; h *= 1099511628211ULL;                     // (separatore: "1|23" e "12|3" diversi)
    }
    snprintf(out, n, "c%016llx", h);
}

// le colonne di un vincolo / indice (posizioni o nomi) sono esattamente quelle della chiave primaria?
static bool same_cols_as_pk(const TableSchema* ts, const int* pkc, int npk, char (*names)[SV_MAX_NAME_LEN], const uint8_t* idx, int n) {
    if (n != npk) return false;
    for (int i = 0; i < npk; i++) {
        bool found = false;
        for (int j = 0; j < n && !found; j++)
            found = names ? !strcasecmp(names[j], ts->columns[pkc[i]].name) : idx[j] == pkc[i];
        if (!found) return false;
    }
    return true;
}
// UNIQUE oltre la chiave primaria pkc[0..npk) (DELETE con lock per riga: vedi sopra); uno che è la chiave non conta
static bool table_has_unique_beyond_pk(const TableSchema* ts, const int* pkc, int npk) {
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].unique) return true;
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_UNIQUE && !same_cols_as_pk(ts, pkc, npk, NULL, ts->constraints[k].cols, ts->constraints[k].ncols)) return true;
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        if (ix->ncols > 0 ? !same_cols_as_pk(ts, pkc, npk, (char (*)[SV_MAX_NAME_LEN])ix->cols, NULL, ix->ncols)
                          : !(npk == 1 && !strcasecmp(ix->col_name, ts->columns[pkc[0]].name))) return true;
    }
    return false;
}

static bool uq_add_group(UqGroup* g, int* ng, const int* cols, int n, const TableSchema* ts, const int* pkc, int npk) {
    if (n < 1 || n > 16) return false;
    UqGroup x = { n, { 0 } };
    for (int i = 0; i < n; i++) x.c[i] = cols[i];
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && x.c[j - 1] > x.c[j]; j--) { int t = x.c[j]; x.c[j] = x.c[j - 1]; x.c[j - 1] = t; }
    if (n == npk) {                                          // la chiave primaria stessa: già coperta dai lock di riga
        bool same = true;
        for (int i = 0; i < n && same; i++) { same = false; for (int j = 0; j < npk; j++) if (pkc[j] == x.c[i]) same = true; }
        if (same) return true;
    }
    for (int i = 0; i < n; i++) {                             // solo tipi con un testo canonico (row_key_text)
        DataType t = ts->columns[x.c[i]].type;
        if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_VARCHAR && t != SV_TYPE_CHAR && t != SV_TYPE_TEXT) return false;
    }
    for (int k = 0; k < *ng; k++) if (g[k].n == x.n && !memcmp(g[k].c, x.c, sizeof(int) * (size_t)n)) return true;
    if (*ng >= UQ_MAX_GROUPS) return false;
    g[(*ng)++] = x;
    return true;
}
// i gruppi UNIQUE oltre la chiave primaria; false = non si sa farne i lock (tipo senza testo canonico, troppi gruppi)
static bool uq_groups(const TableSchema* ts, const int* pkc, int npk, UqGroup* g, int* ng) {
    *ng = 0;
    for (int c = 0; c < ts->num_columns; c++)
        if (ts->columns[c].unique && !uq_add_group(g, ng, &c, 1, ts, pkc, npk)) return false;
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_UNIQUE) continue;
        int cols[16];
        if (c->ncols > 16) return false;
        for (int j = 0; j < c->ncols; j++) cols[j] = c->cols[j];
        if (!uq_add_group(g, ng, cols, c->ncols, ts, pkc, npk)) return false;
    }
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        int cols[16], n = 0;
        if (ix->ncols > 16) return false;
        if (ix->ncols > 0) for (int j = 0; j < ix->ncols; j++) cols[n++] = catalog_get_col_index((TableSchema*)ts, ix->cols[j]);
        else cols[n++] = catalog_get_col_index((TableSchema*)ts, ix->col_name);
        for (int j = 0; j < n; j++) if (cols[j] < 0) return false;   // (indice su un'espressione: non si sa)
        if (!uq_add_group(g, ng, cols, n, ts, pkc, npk)) return false;
    }
    return true;
}
// chiave del lock di un valore del gruppo g: parts = testi canonici delle sue colonne, nell'ordine di g->c
static void uq_key(const UqGroup* g, char parts[][24], char* out, size_t n) {
    char all[17][24];
    int k = 0;
    char* p = all[k++];
    size_t o = (size_t)snprintf(p, 24, "g");
    for (int i = 0; i < g->n && o < 20; i++) o += (size_t)snprintf(p + o, 24 - o, "%d,", g->c[i]);
    for (int i = 0; i < g->n; i++) memcpy(all[k++], parts[i], 24);
    row_key_combine(all, k, out, n);
    out[0] = 'u';
}

// uguaglianze in AND (appiattite) di e: per ogni colonna della chiave il suo testo canonico; false se non si sa
static bool row_and_eqs(const ASTExpr* e, const TableSchema* ts, const int* pkc, int npk, char parts[][24], bool* have) {
    if (!e || e->type != EXPR_BINARY) return true;              // (altre condizioni in AND restringono soltanto)
    if (e->op == OP_AND) return row_and_eqs(e->left, ts, pkc, npk, parts, have) && row_and_eqs(e->right, ts, pkc, npk, parts, have);
    if (e->op != OP_EQ) return true;
    for (int i = 0; i < npk; i++) {
        const Column* col = &ts->columns[pkc[i]];
        const ASTExpr* c = e->left, *v = e->right;
        if (!row_is_pk(c, col->name, ts->name)) { c = e->right; v = e->left; }
        if (!row_is_pk(c, col->name, ts->name)) continue;
        char t[24];
        if (!row_key_text(col, v, t, sizeof(t))) return false;
        if (have[i] && strcmp(parts[i], t)) return false;       // a = 1 AND a = 2: nessuna riga, ma non si complica
        memcpy(parts[i], t, sizeof(t));
        have[i] = true;
    }
    return true;
}
// chiavi composte della condizione: OR di gruppi, ognuno un AND che fissa tutte le colonne della chiave; -1 = non si sa
static int row_where_keys_multi(const ASTExpr* e, const TableSchema* ts, const int* pkc, int npk, char (*keys)[24], int n) {
    if (!e) return -1;
    if (e->type == EXPR_BINARY && e->op == OP_OR) {
        int a = row_where_keys_multi(e->left, ts, pkc, npk, keys, n);
        return a < 0 ? -1 : row_where_keys_multi(e->right, ts, pkc, npk, keys, a);
    }
    if (n >= ROW_LOCK_MAX || npk > 16) return -1;
    char parts[16][24];
    bool have[16] = { false };
    if (!row_and_eqs(e, ts, pkc, npk, parts, have)) return -1;
    for (int i = 0; i < npk; i++) if (!have[i]) return -1;
    row_key_combine(parts, npk, keys[n], sizeof(keys[n]));
    return n + 1;
}

static int g_row_stmts;                    // statement eseguiti con i lock per riga (diagnostica, test)
int db_row_lock_statements(void) { return g_row_stmts; }

// la tabella ha chiavi esterne sue o è riferita da una chiave esterna (anche da se stessa)
static bool table_in_fk(const Database* d, const TableSchema* ts) {
    for (int k = 0; k < ts->num_constraints; k++) if (ts->constraints[k].kind == CONS_FOREIGN) return true;
    for (int t = 0; t < d->num_tables; t++)
        for (int k = 0; k < d->tables[t]->num_constraints; k++)
            if (d->tables[t]->constraints[k].kind == CONS_FOREIGN && !strcasecmp(d->tables[t]->constraints[k].ref_table, ts->name)) return true;
    return false;
}

static void row_lock_refine(const ASTNode* st, LockSet* ls) {
    if (g_chg_lost || ls->overflow || ls->n < 2 || ls->r[ls->n - 1].db != -1 || ls->r[0].db < 0 || ls->r[0].mode != LK_X) return;
    if (st->returning || st->nret) return;
    const char* tname = st->type == NODE_INSERT ? st->insert_stmt.table_name : st->type == NODE_UPDATE ? st->update_stmt.table_name
                      : st->type == NODE_DELETE ? st->delete_stmt.table_name : NULL;
    if (!tname || strcasecmp(tname, ls->r[0].table)) return;
    if (ls->r[0].db >= engine_state_default()->catalog->num_databases) return;
    Database* d = &engine_state_default()->catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, d->name, tname);
    if (!ts) return;
    for (int g = 0; g < d->num_triggers; g++) if (!strcasecmp(d->triggers[g].table_name, ts->name)) return;
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].flags & COLF_GENERATED) return;
    // chiavi esterne: solo INSERT su una tabella figlia (lock S sulla chiave del padre, IS sul padre); UPDATE e DELETE
    // su una tabella con chiavi esterne (o riferita, anche da se stessa: CASCADE / RESTRICT leggono righe di altri) no
    bool fk = table_in_fk(d, ts);
    if (fk && st->type != NODE_INSERT) return;
    for (int i = 1; i < ls->n - 1; i++) {                      // le altre voci: solo i padri delle sue chiavi esterne
        if (ls->r[i].db != ls->r[0].db || ls->r[i].mode != LK_S) return;
        bool parent = false;
        for (int k = 0; k < ts->num_constraints && !parent; k++)
            parent = ts->constraints[k].kind == CONS_FOREIGN && !strcasecmp(ts->constraints[k].ref_table, ls->r[i].table);
        if (!parent) return;
    }
    int pk = -1, npk = 0;
    int pkc[16];                                                // colonne della chiave, nell'ordine della chiave
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; if (npk < 16) pkc[npk] = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk && j < 16; j++) pkc[j] = ts->constraints[k].cols[j];
            if (npk == 1) pk = ts->constraints[k].cols[0];
        }
    if (npk > 16) return;                                       // (non succede: resta la tabella intera)
    char (*keys)[24] = sv_malloc(sizeof(*keys) * ROW_LOCK_MAX);
    if (!keys) return;
    int nk = -1;
    UqGroup ug[UQ_MAX_GROUPS];
    int nug = 0;
    bool uq_delete = false;
    if (st->type == NODE_UPDATE || st->type == NODE_DELETE) {
        if (npk < 1 || (npk == 1 && pk < 0)) { free(keys); return; }
        if (st->type == NODE_UPDATE) {
            if (st->update_stmt.multi_from) { free(keys); return; }
            for (int k = 0; k < st->update_stmt.num_sets; k++) {
                int ci = catalog_get_col_index(ts, st->update_stmt.set_cols[k]);
                if (ci < 0 || col_is_unique(ts, ci)) { free(keys); return; }   // (anche una colonna della chiave)
            }
            nk = npk == 1 ? row_where_keys(st->update_stmt.where, &ts->columns[pk], ts->name, keys, 0)
                          : row_where_keys_multi(st->update_stmt.where, ts, pkc, npk, keys, 0);
        } else {
            if (st->delete_stmt.multi_from) { free(keys); return; }
            if (npk == 1 ? table_has_other_unique(ts, pk) : table_has_unique_beyond_pk(ts, pkc, npk)) {
                if (!uq_groups(ts, pkc, npk, ug, &nug)) { free(keys); return; }
                uq_delete = nug > 0;                             // i valori dopo l'esecuzione (uq_lock_deleted)
            }
            nk = npk == 1 ? row_where_keys(st->delete_stmt.where, &ts->columns[pk], ts->name, keys, 0)
                          : row_where_keys_multi(st->delete_stmt.where, ts, pkc, npk, keys, 0);
        }
    } else if (st->type == NODE_INSERT) {
        const ASTNode* n = st;
        if (n->insert_stmt.select || n->insert_stmt.mode != INS_NORMAL || n->insert_stmt.num_dup || n->insert_stmt.num_rows <= 0) { free(keys); return; }
        nk = 0;
        if (npk == 1 && pk >= 0) {
            int at = -1;                                         // posizione della chiave fra i valori
            if (n->insert_stmt.num_cols == 0) at = pk;
            else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], ts->columns[pk].name)) at = k;
            bool gen = ts->columns[pk].auto_increment;
            if (at < 0 && !gen) { free(keys); return; }          // chiave dal DEFAULT: non si sa
            for (int r = 0; at >= 0 && r < n->insert_stmt.num_rows && nk >= 0; r++) {
                const ASTExpr* v = at < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at] : NULL;
                if (gen && v && (v->type == EXPR_NULL || (v->type == EXPR_INT && v->int_val == 0))) continue;   // generata
                if (nk >= ROW_LOCK_MAX || !row_key_text(&ts->columns[pk], v, keys[nk], sizeof(keys[nk]))) nk = -1;
                else nk++;
            }
        } else if (npk > 1) {                                   // chiave di più colonne: ogni riga deve darle tutte
            int at[16];
            for (int i = 0; i < npk && nk >= 0; i++) {
                at[i] = -1;
                if (n->insert_stmt.num_cols == 0) at[i] = pkc[i];
                else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], ts->columns[pkc[i]].name)) at[i] = k;
                if (at[i] < 0 || ts->columns[pkc[i]].auto_increment) nk = -1;   // dal DEFAULT o generata: non si sa
            }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                char parts[16][24];
                for (int i = 0; i < npk && nk >= 0; i++) {
                    const ASTExpr* v = at[i] < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at[i]] : NULL;
                    if (!row_key_text(&ts->columns[pkc[i]], v, parts[i], sizeof(parts[i]))) nk = -1;
                }
                if (nk < 0) break;
                if (nk >= ROW_LOCK_MAX) { nk = -1; break; }
                row_key_combine(parts, npk, keys[nk], sizeof(keys[nk]));
                nk++;
            }
        }
    }
    // INSERT in una tabella con UNIQUE oltre la chiave: X su ogni valore scritto (NULL: nessun conflitto, nessun lock).
    // Un valore che non si conosce prima di eseguire (espressione, DEFAULT non NULL, AUTO_INCREMENT): la tabella intera
    if (nk >= 0 && st->type == NODE_INSERT && (npk == 1 && pk >= 0 ? table_has_other_unique(ts, pk) : table_has_unique_beyond_pk(ts, pkc, npk))) {
        const ASTNode* n = st;
        if (!uq_groups(ts, pkc, npk, ug, &nug)) nk = -1;
        for (int g = 0; g < nug && nk >= 0; g++) {
            int at[16];
            bool omitted_null = true;                            // colonne omesse: solo se il DEFAULT è NULL
            for (int i = 0; i < ug[g].n; i++) {
                const Column* col = &ts->columns[ug[g].c[i]];
                at[i] = -1;
                if (n->insert_stmt.num_cols == 0) at[i] = ug[g].c[i];
                else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], col->name)) at[i] = k;
                if (at[i] < 0 && (col->auto_increment || (col->has_default && strcasecmp(col->default_val, "NULL")))) omitted_null = false;
            }
            if (!omitted_null) { nk = -1; break; }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                char parts[16][24];
                bool null = false;
                for (int i = 0; i < ug[g].n && nk >= 0 && !null; i++) {
                    const Column* col = &ts->columns[ug[g].c[i]];
                    const ASTExpr* v = at[i] < 0 ? NULL : at[i] < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at[i]] : NULL;
                    if (at[i] < 0 || (v && v->type == EXPR_NULL)) { null = true; break; }
                    if (col->auto_increment || !row_key_text(col, v, parts[i], sizeof(parts[i]))) nk = -1;
                }
                if (nk < 0 || null) continue;
                if (nk >= ROW_LOCK_MAX) { nk = -1; break; }
                uq_key(&ug[g], parts, keys[nk], sizeof(keys[nk]));
                nk++;
            }
        }
    }
    // padri: la chiave riferita da ogni riga inserita (valore letterale, sulla chiave primaria di una colonna del padre)
    LkReq* par = NULL;
    int npar = 0;
    if (nk >= 0 && fk) {
        par = sv_malloc(sizeof(LkReq) * MAX_STMT_LOCKS);
        if (!par) { free(keys); return; }
        const ASTNode* n = st;
        for (int k = 0; k < ts->num_constraints && nk >= 0; k++) {
            const Constraint* c = &ts->constraints[k];
            if (c->kind != CONS_FOREIGN) continue;
            TableSchema* pt = catalog_get_table(engine_state_default()->catalog, d->name, c->ref_table);
            int ppk = -1, nppk = 0;
            for (int q = 0; pt && q < pt->num_columns; q++) if (pt->columns[q].primary_key) { ppk = q; nppk++; }
            if (!pt || c->ncols != 1 || nppk != 1 || strcasecmp(pt->columns[ppk].name, c->ref_cols[0])) { nk = -1; break; }
            int fc = c->cols[0], at = -1;
            if (n->insert_stmt.num_cols == 0) at = fc;
            else for (int q = 0; q < n->insert_stmt.num_cols; q++) if (!strcasecmp(n->insert_stmt.columns[q], ts->columns[fc].name)) at = q;
            if (at < 0) {                                        // dal DEFAULT: solo se NULL (nessun padre da controllare)
                if (ts->columns[fc].has_default && strcasecmp(ts->columns[fc].default_val, "NULL")) nk = -1;
                continue;
            }
            char low[SV_MAX_NAME_LEN];
            size_t ll = strlen(pt->name);
            if (ll >= sizeof(low)) ll = sizeof(low) - 1;
            for (size_t q = 0; q < ll; q++) low[q] = (char)tolower((unsigned char)pt->name[q]);
            low[ll] = '\0';
            bool have_tab = false;
            for (int q = 0; q < npar && !have_tab; q++) have_tab = par[q].mode == LK_IS && !strcmp(par[q].table, low);
            if (!have_tab) { if (npar >= MAX_STMT_LOCKS) { nk = -1; break; } par[npar].db = ls->r[0].db; par[npar].mode = LK_IS; sv_strlcpy(par[npar].table, sizeof(par[npar].table), low); npar++; }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                const ASTExpr* v = at < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at] : NULL;
                if (v && v->type == EXPR_NULL) continue;         // NULL: nessun padre
                char kt[24];
                if (!row_key_text(&pt->columns[ppk], v, kt, sizeof(kt)) || npar >= MAX_STMT_LOCKS || npar >= ROW_LOCK_MAX) { nk = -1; break; }
                LkReq q;
                q.db = ls->r[0].db;
                q.mode = LK_S;
                snprintf(q.table, sizeof(q.table), "%.192s\x1f%.23s", low, kt);
                bool dup = false;
                for (int j = 0; j < npar && !dup; j++) dup = !strcmp(par[j].table, q.table);
                if (!dup) par[npar++] = q;
            }
        }
    }
    if (nk < 0 || nk + npar + 2 > MAX_STMT_LOCKS) { free(keys); free(par); return; }
    // sul posto, senza copiare le voci intere (P3.12: 232 byte l'una): la tabella resta in r[0], la globale in fondo
    LkReq* tab = &ls->r[0];
    uint8_t gmode = ls->r[ls->n - 1].mode;
    tab->mode = LK_IX;
    ls->n = 1;
    for (int j = 0; j < npar; j++) ls->r[ls->n++] = par[j];
    free(par);
    size_t tl = strlen(tab->table);
    for (int k = 0; k < nk; k++) {
        LkReq* q = &ls->r[ls->n];
        size_t kl = strlen(keys[k]);
        if (tl + 1 + kl >= sizeof(q->table)) kl = sizeof(q->table) - tl - 2;
        q->db = tab->db;
        q->mode = LK_X;
        memcpy(q->table, tab->table, tl);
        q->table[tl] = '\x1f';
        memcpy(q->table + tl + 1, keys[k], kl);
        q->table[tl + 1 + kl] = '\0';
        bool dup = false;
        for (int j = 1; j < ls->n && !dup; j++) dup = !strcmp(ls->r[j].table, q->table);
        if (!dup) ls->n++;
    }
    LkReq* glob = &ls->r[ls->n++];
    glob->db = -1;
    glob->mode = gmode;
    glob->table[0] = '*';
    glob->table[1] = '\0';
    g_row_stmts++;
    free(keys);
    if (uq_delete) {
        g_uq.on = true;
        g_uq.db = tab->db;
        sv_strlcpy(g_uq.lk_table, sizeof(g_uq.lk_table), tab->table);
        sv_strlcpy(g_uq.table, sizeof(g_uq.table), ts->name);
        sv_strlcpy(g_uq.dbname, sizeof(g_uq.dbname), d->name);
    }
}

// dopo un DELETE con lock per riga (g_uq): X sui valori UNIQUE delle righe che ha tolto (le immagini nelle voci delle
// modifiche, seq > after). Senza attese: lo statement tiene ancora il motore, e nessun altro può tenere quei valori (chi
// li ha inseriti tiene anche la chiave della riga, che questo DELETE ha già preso). false solo per una collisione
// dell'hash con un valore tenuto da un altro: il chiamante annulla la transazione (come un deadlock)
bool uq_lock_deleted(uint64_t after) {
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, g_uq.dbname, g_uq.table);
    int tid = ctab_id(g_uq.dbname, g_uq.table, false);
    if (!ts || tid < 0) return true;
    int pkc[16], npk = 0;
    for (int c = 0; c < ts->num_columns && npk < 16; c++) if (ts->columns[c].primary_key) pkc[npk++] = c;
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY && ts->constraints[k].ncols <= 16) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk; j++) pkc[j] = ts->constraints[k].cols[j];
        }
    UqGroup ug[UQ_MAX_GROUPS];
    int nug = 0;
    if (!uq_groups(ts, pkc, npk, ug, &nug) || !nug) return true;
    uint64_t tx = g_db.exec_ctx.tx_id;
    const void* owner = lock_owner();
    bool ok = true;
    for (int i = g_nchg - 1; i >= 0 && g_chg[i].seq > after && ok; i--) {
        const TxChange* c = &g_chg[i];
        if (c->tx != tx || c->tid != (uint16_t)tid || c->type != LOG_DELETE || !c->old) continue;
        Tuple* t = tuple_deserialize(c->old, c->ol, ts);
        if (!t) continue;
        for (int g = 0; g < nug && ok; g++) {
            char parts[16][24];
            bool skip = false;
            for (int j = 0; j < ug[g].n && !skip; j++) {
                int ci = ug[g].c[j];
                Value* v = ci < t->num_values ? &t->values[ci] : NULL;
                char txt[32];
                if (!v || v->is_null) { skip = true; break; }
                if (ts->columns[ci].type == SV_TYPE_INT || ts->columns[ci].type == SV_TYPE_BIGINT) {
                    snprintf(txt, sizeof(txt), "%lld", ts->columns[ci].type == SV_TYPE_INT ? (long long)v->int_val : (long long)v->bigint_val);
                    if (!row_key_of_value(&ts->columns[ci], txt, parts[j], sizeof(parts[j]))) skip = true;
                } else if (!row_key_of_value(&ts->columns[ci], v->str_val ? v->str_val : "", parts[j], sizeof(parts[j]))) skip = true;
            }
            if (skip) continue;
            char key[24];
            uq_key(&ug[g], parts, key, sizeof(key));
            LkReq q;
            q.db = g_uq.db;
            q.mode = LK_X;
            snprintf(q.table, sizeof(q.table), "%.192s\x1f%.23s", g_uq.lk_table, key);
            ok = lk_try(owner, &q, 1);
        }
        tuple_free_with_schema(t, ts);
    }
    return ok;
}


// P1.18: SELECT ... WHERE pk = v [OR / IN ...] FOR UPDATE (FOR SHARE) su una tabella: IX + X sulle chiavi (IS + S). Prima un
// lock S sulla tabella fino al COMMIT: due transazioni che leggevano con FOR UPDATE righe diverse e poi le aggiornavano
// (il carrello di un negozio) convertivano entrambe S -> X e una finiva in deadlock (1213)
static void row_lock_select(const ASTNode* st, const TokenList* tl, LockSet* ls) {
    if (g_chg_lost || ls->overflow || ls->n != 2 || ls->r[1].db != -1 || ls->r[0].db < 0 || (ls->r[0].mode != LK_S && ls->r[0].mode != LK_X)) return;
    if (st->type != NODE_SELECT || st->select_stmt.num_joins || st->select_stmt.from_sub || st->select_stmt.set_next ||
        st->select_stmt.from_tf || st->select_stmt.num_ctes || !st->select_stmt.where) return;
    const char* tname = st->select_stmt.table_name;
    if (!tname[0] || strcasecmp(tname, ls->r[0].table) || ls->r[0].db >= engine_state_default()->catalog->num_databases) return;
    Database* d = &engine_state_default()->catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, d->name, tname);
    if (!ts) return;
    int pk = -1, npk = 0;
    int pkc[16];                                                // (anche chiavi di più colonne, come row_lock_refine)
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; if (npk < 16) pkc[npk] = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk && j < 16; j++) pkc[j] = ts->constraints[k].cols[j];
            if (npk == 1) pk = ts->constraints[k].cols[0];
        }
    if (npk < 1 || npk > 16 || (npk == 1 && pk < 0)) return;
    bool share = false;
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")) share = true;
        if (t->text && !strcasecmp(t->text, "LOCK") && tl->tokens[i + 1].type == TOK_IN) share = true;
    }
    char (*keys)[24] = sv_malloc(sizeof(*keys) * ROW_LOCK_MAX);
    if (!keys) return;
    const char* alias = st->select_stmt.table_alias[0] ? st->select_stmt.table_alias : ts->name;
    int nk;
    if (npk == 1) {
        nk = row_where_keys(st->select_stmt.where, &ts->columns[pk], alias, keys, 0);
        if (nk < 0 && strcasecmp(alias, ts->name)) nk = row_where_keys(st->select_stmt.where, &ts->columns[pk], ts->name, keys, 0);
    } else nk = strcasecmp(alias, ts->name) ? -1 : row_where_keys_multi(st->select_stmt.where, ts, pkc, npk, keys, 0);   // (alias: la tabella)
    if (nk < 0 || nk + 2 > MAX_STMT_LOCKS) { free(keys); return; }
    LkReq tab = ls->r[0], glob = ls->r[1];
    tab.mode = share ? LK_IS : LK_IX;
    ls->n = 0;
    ls->r[ls->n++] = tab;
    for (int k = 0; k < nk; k++) {
        LkReq q;
        q.db = tab.db;
        q.mode = share ? LK_S : LK_X;
        snprintf(q.table, sizeof(q.table), "%.192s\x1f%.23s", tab.table, keys[k]);
        bool dup = false;
        for (int j = 1; j < ls->n && !dup; j++) dup = !strcmp(ls->r[j].table, q.table);
        if (!dup) ls->r[ls->n++] = q;
    }
    ls->r[ls->n++] = glob;
    g_row_stmts++;
    free(keys);
}

// P1.18: SKIP LOCKED possibile? Una sola tabella (niente join, sottoquery da tabella, UNION, CTE, GROUP BY), chiave
// primaria di una colonna intera o di testo, e il risultato la riporta (SELECT * o la colonna): IX sulla tabella
static bool skip_locked_prepare(const ASTNode* st, LockSet* ls) {
    if (ls->overflow || ls->n != 2 || ls->r[1].db != -1 || ls->r[0].db < 0 || ls->r[0].mode != LK_X) return false;
    if (st->type != NODE_SELECT || st->select_stmt.num_joins || st->select_stmt.from_sub || st->select_stmt.set_next ||
        st->select_stmt.from_tf || st->select_stmt.num_ctes || st->select_stmt.num_group || st->select_stmt.distinct) return false;
    if (ls->r[0].db >= engine_state_default()->catalog->num_databases) return false;
    Database* d = &engine_state_default()->catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, d->name, st->select_stmt.table_name);
    if (!ts || strcasecmp(ts->name, ls->r[0].table)) return false;
    int pk = -1, npk = 0;
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) { npk = ts->constraints[k].ncols; if (npk == 1) pk = ts->constraints[k].cols[0]; }
    if (npk != 1 || pk < 0) return false;
    int t = ts->columns[pk].type;
    if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_VARCHAR && t != SV_TYPE_CHAR && t != SV_TYPE_TEXT) return false;
    bool has = false;
    for (int i = 0; i < st->select_stmt.num_cols && !has; i++) {
        const ASTExpr* e = st->select_stmt.columns[i];
        has = e && (e->type == EXPR_STAR || (e->type == EXPR_COLUMN && !strcasecmp(e->col_name, ts->columns[pk].name) && !e->alias[0]));
    }
    if (!has) return false;
    ls->r[0].mode = LK_IX;
    ls->skip = true;
    ls->skip_db = ls->r[0].db;
    sv_strlcpy(ls->skip_table, sizeof(ls->skip_table), ls->r[0].table);
    sv_strlcpy(ls->skip_pk, sizeof(ls->skip_pk), ts->columns[pk].name);
    g_row_stmts++;
    return true;
}

QueryResult* exec_tracked(ASTNode* st);
// P1.18: esegue la SELECT ... FOR UPDATE SKIP LOCKED senza LIMIT / OFFSET, poi tiene nell'ordine le righe di cui prende
// il lock X senza aspettare, fino al LIMIT. Le righe bloccate da altri non escono (come InnoDB)
QueryResult* skip_locked_rows(ASTNode* st, const LockSet* ls) {
    bool had = st->select_stmt.has_limit;
    int lim = st->select_stmt.limit, off = st->select_stmt.offset;
    st->select_stmt.has_limit = false;
    st->select_stmt.offset = 0;
    QueryResult* r = exec_tracked(st);
    st->select_stmt.has_limit = had;
    st->select_stmt.limit = lim;
    st->select_stmt.offset = off;
    if (!r || !r->success) return r;
    int pc = -1;
    for (int c = 0; c < r->num_cols && pc < 0; c++) {
        const char* nm = r->col_names[c];
        const char* dot = nm ? strrchr(nm, '.') : NULL;
        if (nm && (!strcasecmp(nm, ls->skip_pk) || (dot && !strcasecmp(dot + 1, ls->skip_pk)))) pc = c;
    }
    TableSchema* ts = ls->skip_db < engine_state_default()->catalog->num_databases ? catalog_get_table(engine_state_default()->catalog, engine_state_default()->catalog->databases[ls->skip_db].name, ls->skip_table) : NULL;
    int ci = ts ? catalog_get_col_index(ts, ls->skip_pk) : -1;
    if (pc < 0 || ci < 0) { db_result_free(r); return result_error("SKIP LOCKED: the primary key is not in the result"); }
    const void* owner = lock_owner();
    long long want = had ? (long long)off + lim : -1;
    int kept = 0, seen = 0;
    for (int i = 0; i < r->num_rows; i++) {
        bool keep = false;
        if (want < 0 || seen < want) {
            char key[24];
            LkReq q;
            q.db = ls->skip_db;
            q.mode = LK_X;
            if (!r->rows[i].cells[pc].is_null && row_key_of_value(&ts->columns[ci], r->rows[i].cells[pc].value, key, sizeof(key))) {
                snprintf(q.table, sizeof(q.table), "%.192s\x1f%.23s", ls->skip_table, key);
                keep = lk_try(owner, &q, 1);
            }
        }
        if (keep) { seen++; if (seen > off) { r->rows[kept++] = r->rows[i]; continue; } }
        if (!r->block_cells) free(r->rows[i].cells);         // (in un blocco unico: si libera tutto con il risultato)
    }
    r->num_rows = kept;
    return r;
}

// P1.22: una DDL che dice le sue tabelle (quelle del suo testo, con le chiavi esterne, viste e procedure che nomina):
// aspetta solo le transazioni che le hanno usate. Le altre (DATABASE, VACUUM, OPTIMIZE, BACKUP, utenti, CALL che crea
// tabelle) prendono il lock globale esclusivo come prima
static bool ddl_table_scoped(const ASTNode* st) {
    switch (st->type) {
    case NODE_CREATE_TABLE: case NODE_CREATE_INDEX: case NODE_CREATE_VIEW: case NODE_DROP_TABLE: case NODE_DROP_VIEW:
    case NODE_DROP_INDEX: case NODE_ALTER_TABLE: case NODE_TRUNCATE: case NODE_CREATE_TRIGGER: case NODE_DROP_TRIGGER:
    case NODE_CREATE_PROCEDURE: case NODE_DROP_PROCEDURE:
        return true;
    default:
        return false;
    }
}

// P1.22: lock dei metadati, come i metadata lock di MySQL: voce "\x1d<tabella>" per ogni tabella dello statement,
// IS per chi la usa (tenuta fino a COMMIT / ROLLBACK anche da una lettura: lk_release_reads lascia gli IS) e X per la
// DDL che la cambia. false se non ci stanno (il chiamante torna al lock globale)
static bool ls_add_mdl(LockSet* ls, uint8_t mode) {
    int base = ls->n, add = 0;
    for (int i = 0; i < base; i++) if (ls->r[i].db >= 0 && !strchr(ls->r[i].table, '\x1f')) add++;
    if (base + add > MAX_STMT_LOCKS) return false;
    for (int i = 0; i < base; i++) {
        if (ls->r[i].db < 0 || strchr(ls->r[i].table, '\x1f')) continue;
        LkReq* m = &ls->r[ls->n++];
        m->db = ls->r[i].db;
        snprintf(m->table, sizeof(m->table), "\x1d%.192s", ls->r[i].table);
        m->mode = mode;
    }
    return true;
}

static _Thread_local LockSet g_ls_slot;
static _Thread_local bool g_ls_busy;
LockSet* ls_take(void) {
    if (g_ls_busy) return sv_malloc(sizeof(LockSet));
    g_ls_busy = true;
    return &g_ls_slot;
}
void ls_give(LockSet* ls) {
    if (ls == &g_ls_slot) g_ls_busy = false;
    else free(ls);
}

void stmt_locks(const ASTNode* st, const TokenList* tl, LockSet* ls, int dbi) {
    g_uq.on = false;
    ls->n = 0;
    ls->overflow = false;
    ls->nowait = false;
    ls->skip = false;
    for (int i = 1; tl && i < tl->count; i++)                   // ... FOR UPDATE NOWAIT / FOR SHARE NOWAIT
        if (tl->tokens[i].text && !strcasecmp(tl->tokens[i].text, "NOWAIT") && tl->tokens[i - 1].text &&
            (!strcasecmp(tl->tokens[i - 1].text, "UPDATE") || !strcasecmp(tl->tokens[i - 1].text, "SHARE"))) ls->nowait = true;
    int kind = stmt_lock_kind(st);
    if (kind == 2 && call_changes_schema(st, dbi)) kind = 3;
    if (kind == 0) return;
    bool scoped = kind == 3 && ddl_table_scoped(st);
    // SELECT ... FOR UPDATE: X sulle tabelle (prima S, come una lettura: due transazioni leggevano la stessa riga "per
    // aggiornarla" e poi andavano in deadlock all'UPDATE, la coda dei job di Laravel con due worker). row_lock_select
    // lo riduce a IX + X sulle righe quando la condizione dice le chiavi
    bool for_upd = kind == 1 && locking_read(tl) && !share_read(tl);
    if (kind != 3 || scoped) ls_scan_tokens(ls, dbi, tl, kind == 1 && !for_upd ? LK_S : LK_X, 0);
    bool global_x = (kind == 3 && !scoped) || ls->overflow;
    if (global_x) ls->n = 0;
    LkReq* g = &ls->r[ls->n < MAX_STMT_LOCKS ? ls->n : MAX_STMT_LOCKS - 1];
    g->db = -1;
    snprintf(g->table, sizeof(g->table), "*");
    // la voce globale: IS per gli statement, IX per una DDL con le sue tabelle (compatibili: aspettano solo i lock dei
    // metadati delle stesse tabelle), X per il resto (in conflitto con ogni transazione aperta)
    g->mode = global_x ? LK_X : scoped ? LK_IX : LK_IS;
    if (ls->n < MAX_STMT_LOCKS) ls->n++;
    // P1.18: FOR UPDATE SKIP LOCKED (le code: un worker prende il primo job libero, gli altri il successivo) su una
    // tabella con chiave di una colonna che il risultato riporta: IX sulla tabella invece di X, poi le righe del
    // risultato prese senza aspettare (skip_locked_rows). Le righe non confermate di altri hanno il loro lock X: saltate
    if (for_upd && g_row_locks_on && !global_x && skip_locked_tokens(tl) && skip_locked_prepare(st, ls)) {}
    else if (kind == 2 && g_row_locks_on) row_lock_refine(st, ls);
    else if (kind == 1 && g_row_locks_on && locking_read(tl)) row_lock_select(st, tl, ls);
    if (global_x) return;
    if (!ls_add_mdl(ls, scoped ? LK_X : LK_IS)) {      // troppe voci: come prima di P1.22 (S globale, X per la DDL)
        for (int i = 0; i < ls->n; i++) if (ls->r[i].db < 0) ls->r[i].mode = scoped ? LK_X : LK_S;
    }
}

const void* lock_owner(void);
void session_save(DbSession* s);
void session_load(const DbSession* s);
DbSession  g_default_session;
DbSession* g_active;
_Thread_local DbSession* g_thr_sess;      // la sessione che questo thread ha reso attiva (NULL = la predefinita)
void db_lock_api(void) {
    for (;;) {
        unsigned long long seq = lk_sess_seq();
        DB_LOCK_RAW();
        if (g_lock_depth > 1 || !g_active || g_active == g_thr_sess) return;   // (già dentro, nessuna sessione, la mia)
        db_unlock();
        lk_wait_sess(seq, 200);                       // fino a db_session_leave (lk_notify) o 200 ms
    }
}

// prende i lock; 0 = presi, 1 = deadlock, 2 = tempo scaduto. Mentre aspetta lascia il motore
// (la sessione esce, il lock del motore si libera, l'hook del thread lascia passare gli altri)
uint64_t g_stmt_tx;                // statement DML senza transazione in corso (P1.17): id delle sue modifiche
uint64_t owner_tx(const void* owner) {
    if (owner == (const void*)&g_default_session) return g_active ? g_default_session.tx_id : g_db.exec_ctx.tx_id ? g_db.exec_ctx.tx_id : g_stmt_tx;
    if (owner == (const void*)g_active) return g_db.exec_ctx.tx_id ? g_db.exec_ctx.tx_id : g_stmt_tx;
    return ((const DbSession*)owner)->tx_id;
}

// lettura senza attesa: le tabelle in scrittura altrui si leggono nella versione confermata, le altre
// con il lock S solito. true = fatto (heap_snapshot impostato per questo thread)
bool try_snapshot(const LockSet* ls) {
    const void* owner = lock_owner();
    LkReq rest[MAX_STMT_LOCKS];
    int nr = 0;
    snapshot_clear();
    uint64_t mytx = owner_tx(owner);
    for (int i = 0; i < ls->n; i++) {
        const LkReq* q = &ls->r[i];
        // chi scrive la tabella: una transazione col lock X, o (P1.18) più transazioni con IX, ognuna sulle sue righe
        const void* hs[16];
        int nh = q->mode == LK_S && q->db >= 0 ? lk_holders(q->db, q->table, owner, LK_S, hs, 16) : 0;
        if (nh > 0) {
            bool ok = nh <= 16;
            for (int h = 0; ok && h < nh; h++) if (!owner_tx(hs[h])) ok = false;   // statement in autocommit: si aspetta
            if (!ok || !snapshot_build(nh == 1 ? owner_tx(hs[0]) : 0, mytx, q->db, q->table, &g_snaps[g_nsnaps])) { snapshot_clear(); return false; }
            g_nsnaps++;
        } else rest[nr++] = *q;
    }
    if (!g_nsnaps) return false;
    if (lk_acquire(owner, rest, nr) != LK_GRANTED) { lk_cancel_wait(owner); snapshot_clear(); return false; }
    heap_snapshot_set(g_snaps, g_nsnaps);
    return true;
}

// fuori dal motore e dalla sessione finché un lock cambia (o arriva deadline), poi di nuovo dentro con la sessione.
// Solo al primo livello (g_lock_depth == 1): chi aspetta non tiene il motore, così chi deve rilasciare può entrare.
// Usata dall'attesa dei lock delle tabelle e da SELECT GET_LOCK(nome, secondi) (AUD-8)
// fn(arg) fuori dal motore (col motore in esclusiva a profondità 1): la sessione attiva esce (le altre entrano),
// poi rientra. Per le attese dei lock e per l'fsync del group commit (P1.20)
void engine_step_out(void (*fn)(void*), void* arg) {
    DbSession* s = g_active;
    int depth = g_lock_depth;                       // 1, o 2 dentro db_session_enter_hold
    if (s) { session_save(s); session_load(&g_default_session); g_active = NULL; }
    g_lock_depth = 0;
    if (s) lk_notify();                             // la sessione è uscita: chi aspettava di entrare entra
    bool hs = g_holds_stmt;                         // (anche g_stmt_rw: chi tiene il lock aspettato può essere non sicuro)
    sv_rw_wrunlock(&g_db_rw);
    if (hs) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
    sv_rw_wrunlock(&g_writer_mx);                   // (anche gli altri scrittori: chi tiene il lock deve poter finire)
    fn(arg);
    sv_rw_wr(&g_writer_mx);
    if (hs) { atomic_fetch_add(&g_stmt_waiting, 1); sv_rw_wr(&g_stmt_rw); atomic_fetch_sub(&g_stmt_waiting, 1); g_holds_stmt = true; }
    wr_acquire_db();
    g_lock_depth = depth;
    if (s) {
        while (g_active) {                          // un'altra sessione è dentro: si aspetta che esca
            unsigned long long seq2 = lk_sess_seq();
            g_lock_depth = 0;
            sv_rw_wrunlock(&g_db_rw);
            if (hs) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
            sv_rw_wrunlock(&g_writer_mx);
            if (g_wait_leave) g_wait_leave(g_wait_ud);
            lk_wait_sess(seq2, 200);
            if (g_wait_enter) g_wait_enter(g_wait_ud);
            sv_rw_wr(&g_writer_mx);
            if (hs) { atomic_fetch_add(&g_stmt_waiting, 1); sv_rw_wr(&g_stmt_rw); atomic_fetch_sub(&g_stmt_waiting, 1); g_holds_stmt = true; }
            wr_acquire_db();
            g_lock_depth = depth;
        }
        session_save(&g_default_session);
        session_load(s);
        g_active = s;
    }
}

static void lock_wait_fn(void* a) { LockWaitArg* w = a; wait_lock_change(w->seq, w->deadline); }
void wait_outside_engine(unsigned long long seq, double deadline) {
    LockWaitArg w = { seq, deadline };
    engine_step_out(lock_wait_fn, &w);
}


