#include "parser.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <strings.h>
#include <errno.h>
#include "sv_alloc.h"

typedef struct {
    TokenList* tokens;
    int        pos;
    ParseResult* result;
    int        depth;          // annidamento corrente delle espressioni
    char       qual_db[64];    // database dei nomi db.tabella dello statement ("" = nessuno)
    bool       plain_table;    // lo statement usa anche tabelle senza database
    int        gs_nested;      // rilettura di una SELECT con ROLLUP / CUBE / GROUPING SETS (un ramo)
    char       tok_db[64];     // database dell'ultimo nome di tabella letto ("" = senza)
    char       dbs[SV_MAX_STMT_DBS][64];   // tutti i database nominati dallo statement
    int        ndbs;
    int        ntables;        // nomi di tabella letti nello statement (il primo è la destinazione di INSERT / UPDATE / DELETE)
    bool       first_qualified;
} ParserState;

#define MAX_EXPR_DEPTH 128     // parentesi, operatori e funzioni annidati

// l'ultimo token è sempre TOK_EOF: non si va mai oltre (prima consume() avanzava fuori
// dall'array e i messaggi d'errore leggevano memoria non inizializzata)
static Token peek(ParserState* ps) {
    int last = ps->tokens->count - 1;
    return ps->tokens->tokens[ps->pos < last ? ps->pos : last];
}
static Token consume(ParserState* ps) {
    Token t = peek(ps);
    if (ps->pos < ps->tokens->count - 1) ps->pos++;
    return t;
}
static bool match(ParserState* ps, TokenType tt) {
    if (peek(ps).type == tt) { consume(ps); return true; }
    return false;
}
// nome leggibile di un tipo di token (per i messaggi d'errore)
static const char* token_name(TokenType tt) {
    static const char* const NAMES[] = {
        "SELECT", "FROM", "WHERE", "INSERT", "INTO", "VALUES", "UPDATE", "SET", "DELETE", "CREATE",
        "TABLE", "DATABASE", "DROP", "ALTER", "INDEX", "VIEW", "AND", "OR", "NOT", "IN", "IS",
        "NULL", "LIKE", "BETWEEN", "ORDER", "BY", "ASC", "DESC", "LIMIT", "JOIN", "LEFT",
        "RIGHT", "ON", "AS", "DISTINCT", "GROUP", "HAVING", "UNION", "ALL", "EXISTS", "CASE",
        "WHEN", "THEN", "ELSE", "END", "BEGIN", "COMMIT", "ROLLBACK", "TRANSACTION", "USE",
        "SHOW", "DESCRIBE", "EXPLAIN", "TRUNCATE", "KEY", "SAVEPOINT", "TO", "TRIGGER", "BEFORE", "AFTER",
        "FOR", "EACH", "ROW", "RENAME", "BOOLEAN",
        "an integer", "a number", "a string", "a name", "'*'", "','", "';'", "'.'",
        "'('", "')'", "'='", "'!='", "'<'", "'>'", "'<='", "'>='", "'+'", "'-'",
        "'/'", "'%'", "end of statement", "invalid token",
    };
    static const char* const MORE[] = { "':'", "':='", "'||'", "'&&'", "'|'", "'&'", "'^'", "'~'", "'<<'", "'>>'", "'<=>'", "'?'" };
    _Static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == TOK_ERROR + 1, "token_name non allineato a TokenType");
    _Static_assert(sizeof(MORE) / sizeof(MORE[0]) == TOK_PARAM - TOK_ERROR, "token_name non allineato a TokenType");
    if (tt > TOK_ERROR && tt <= TOK_PARAM) return MORE[tt - TOK_ERROR - 1];
    return (tt >= 0 && tt <= TOK_ERROR) ? NAMES[tt] : "?";
}

static bool expect(ParserState* ps, TokenType tt) {
    if (match(ps, tt)) return true;
    if (!ps->result->success) return false;   // vale il primo errore (il più preciso)
    Token t = peek(ps);
    if (t.type == TOK_ERROR && strchr(t.text, ' '))      // messaggio del lexer (stringa troppo lunga, ...)
        snprintf(ps->result->error, sizeof(ps->result->error), "%.200s (line %d)", t.text, t.line);
    else if (t.type == TOK_ERROR)
        snprintf(ps->result->error, sizeof(ps->result->error), "Unexpected character '%.8s' (line %d)", t.text, t.line);
    else if (t.type == TOK_EOF)
        snprintf(ps->result->error, sizeof(ps->result->error), "Expected %s but the statement ended (line %d)",
                 token_name(tt), t.line);
    else
        snprintf(ps->result->error, sizeof(ps->result->error), "Expected %s near '%.40s' (line %d)",
                 token_name(tt), t.text, t.line);
    ps->result->success = false;
    return false;
}

// nome di tabella, anche qualificato col database (shop.prodotto): il database va nello statement.
// Per ora un solo database per statement (quello dei nomi qualificati)
static bool next_is(ParserState* ps, int ahead, TokenType tt);
static void parse_fail(ParserState* ps, const char* msg, Token at);
static Token table_tok(ParserState* ps) {
    Token t = consume(ps);
    if (t.type != TOK_IDENTIFIER) return t;
    if (ps->ntables++ == 0) ps->first_qualified = peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER);
    if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) {
        consume(ps);
        Token n = consume(ps);
        if (strlen(t.text) >= sizeof(ps->qual_db)) { parse_fail(ps, "Database name is too long", t); return n; }
        bool is_info = !strcasecmp(t.text, "information_schema");
        if (ps->qual_db[0] && strcasecmp(ps->qual_db, t.text) && (is_info || !strcasecmp(ps->qual_db, "information_schema")))
            parse_fail(ps, "information_schema cannot be joined with tables of other databases", t);
        else if (!ps->qual_db[0]) sv_strlcpy(ps->qual_db, sizeof(ps->qual_db), t.text);
        sv_strlcpy(ps->tok_db, sizeof(ps->tok_db), is_info ? "" : t.text);   // information_schema: tabelle virtuali
        bool seen = false;                                  // elenco dei database (permessi)
        for (int i = 0; i < ps->ndbs; i++) if (!strcasecmp(ps->dbs[i], t.text)) seen = true;
        if (!seen && !is_info) {
            if (ps->ndbs >= SV_MAX_STMT_DBS) {
                char m[64]; snprintf(m, sizeof(m), "Too many databases in one statement (max %d)", SV_MAX_STMT_DBS);
                parse_fail(ps, m, t);
            }
            else sv_strlcpy(ps->dbs[ps->ndbs++], 64, t.text);
        }
        return n;
    }
    ps->plain_table = true;
    ps->tok_db[0] = '\0';
    return t;
}

// corpo salvato come testo (routine, trigger, evento): i nomi qualificati che contiene (INSERT INTO altro.t) contano
// quando il corpo gira, non per decidere in che database si crea l'oggetto (prima CREATE PROCEDURE p() INSERT INTO
// b.t ... creava p nel database b, e un trigger con un corpo così era rifiutato come "tabelle di database diversi")
typedef struct { char qual_db[64]; bool plain, first; int ndbs, ntables; } QualSave;
static void qual_save(const ParserState* ps, QualSave* q) {
    memcpy(q->qual_db, ps->qual_db, sizeof(q->qual_db));
    q->plain = ps->plain_table; q->first = ps->first_qualified; q->ndbs = ps->ndbs; q->ntables = ps->ntables;
}
static void qual_restore(ParserState* ps, const QualSave* q) {
    memcpy(ps->qual_db, q->qual_db, sizeof(ps->qual_db));
    ps->plain_table = q->plain; ps->first_qualified = q->first; ps->ndbs = q->ndbs; ps->ntables = q->ntables;
}

static void add_stmt(ParserState* ps, ASTNode* stmt) {
    if (ps->result->count >= ps->result->capacity) {
        ps->result->capacity = ps->result->capacity ? ps->result->capacity * 2 : 16;
        ps->result->statements = sv_realloc(ps->result->statements,
                                          ps->result->capacity * sizeof(ASTNode*));
    }
    ps->result->statements[ps->result->count++] = stmt;
}


// copia un testo del token in un campo dell'AST; se non entra lo statement viene rifiutato
// (troncarlo in silenzio poteva far coincidere due nomi lunghi diversi)
static void copy_text(ParserState* ps, char* dst, size_t cap, const char* src) {
    size_t n = strlen(src);
    if (n >= cap) {
        if (ps->result->success) {
            snprintf(ps->result->error, sizeof(ps->result->error),
                     "Name or value too long (max %d characters): %.40s...", (int)cap - 1, src);
            ps->result->success = false;
        }
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static ASTNode* parse_select(ParserState* ps);
static ASTNode* parse_query(ParserState* ps);
static void free_node(ASTNode* n);
void ast_node_free(ASTNode* n) { free_node(n); }
static bool parse_type_spec(ParserState* ps, ColumnDef* cd);
static bool parse_target(ParserState* ps, char* out, size_t n);

static void parse_fail(ParserState* ps, const char* msg, Token at);

static void parse_fail(ParserState* ps, const char* msg, Token at) {
    if (!ps->result->success) return;
    if (at.type == TOK_EOF)
        snprintf(ps->result->error, sizeof(ps->result->error), "%s, but the statement ended (line %d)", msg, at.line);
    else
        snprintf(ps->result->error, sizeof(ps->result->error), "%s near '%.60s' at line %d", msg, at.text, at.line);
    ps->result->success = false;
}

// ═════════════════════════════════════════════════════════════════
//  Espressioni
//    espr       := or_espr
//    or_espr    := and_espr { OR and_espr }
//    and_espr   := not_espr { AND not_espr }
//    not_espr   := NOT not_espr | predicato
//    predicato  := somma [ op_confronto somma
//                        | IS [NOT] NULL
//                        | [NOT] LIKE somma
//                        | [NOT] BETWEEN somma AND somma
//                        | [NOT] IN '(' espr { , espr } ')' ]
//    somma      := prodotto { (+ | -) prodotto }
//    prodotto   := unario { (* | /) unario }
//    unario     := - unario | + unario | primario
//    primario   := numero | 'testo' | NULL | colonna | tabella.colonna
//                | funzione '(' [ espr { , espr } ] ')'
//                | aggregato '(' [DISTINCT] ( * | espr ) ')'
//                | '(' espr ')'
// ═════════════════════════════════════════════════════════════════

static void subq_release(SubQuery* q) {
    if (!q || --q->refs > 0) return;
    if (q->plan && q->plan_free) q->plan_free(q->plan);
    free_node(q->node);
    free(q);
}

// un'espressione in più in PARTITION BY (is_ord = false) o ORDER BY di una finestra; false = memoria esaurita
// (x è liberata). Il limite (SV_MAX_ORDER) lo controlla chi legge il testo.
static bool win_add(WindowSpec* w, bool is_ord, ASTExpr* x, bool desc) {
    if (!x) return false;
    int* n = is_ord ? &w->nord : &w->npart;
    int* cap = is_ord ? &w->cap_ord : &w->cap_part;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 4;
        ASTExpr** a = sv_realloc(is_ord ? w->ord : w->part, sizeof(ASTExpr*) * (size_t)nc);
        if (!a) { ast_expr_free(x); return false; }
        if (is_ord) w->ord = a; else w->part = a;
        if (is_ord) {
            bool* d = sv_realloc(w->desc, sizeof(bool) * (size_t)nc);
            if (!d) { ast_expr_free(x); return false; }
            w->desc = d;
        }
        *cap = nc;
    }
    if (is_ord) { w->ord[*n] = x; w->desc[*n] = desc; }
    else w->part[*n] = x;
    (*n)++;
    return true;
}

// le liste di una finestra (non la struttura)
static void win_clear(WindowSpec* w) {
    for (int i = 0; i < w->npart; i++) ast_expr_free(w->part[i]);
    for (int i = 0; i < w->nord; i++) ast_expr_free(w->ord[i]);
    free(w->part); free(w->ord); free(w->desc);
    w->part = w->ord = NULL; w->desc = NULL;
    w->npart = w->nord = w->cap_part = w->cap_ord = 0;
}

static void win_free(WindowSpec* w) {
    if (!w) return;
    win_clear(w);
    free(w);
}

// ── segnaposto dei prepared statement (P2.2) ────────────────────
static _Thread_local struct { bool on; ASTExpr** v; int n, cap; } g_preg;

static void preg_add(ASTExpr* e) {
    if (g_preg.n == g_preg.cap) {
        int nc = g_preg.cap ? g_preg.cap * 2 : 16;
        g_preg.v = sv_realloc(g_preg.v, sizeof(ASTExpr*) * (size_t)nc);
        g_preg.cap = nc;
    }
    g_preg.v[g_preg.n++] = e;
}

static void preg_drop(const ASTExpr* e) {
    for (int i = 0; i < g_preg.n; i++) if (g_preg.v[i] == e) { g_preg.v[i] = g_preg.v[--g_preg.n]; return; }
}

void parser_params_begin(void) {
    free(g_preg.v);
    memset(&g_preg, 0, sizeof(g_preg));
    g_preg.on = true;
}

int parser_params_end(ASTExpr*** nodes) {
    *nodes = g_preg.v;
    int n = g_preg.n;
    memset(&g_preg, 0, sizeof(g_preg));
    return n;
}

void ast_expr_free(ASTExpr* e) {
    if (!e) return;
    if (e->param && g_preg.on) preg_drop(e);
    if (e->type == EXPR_STRING) free(e->str_val);
    subq_release(e->subq);
    win_free(e->win);
    ast_expr_free(e->left);
    ast_expr_free(e->right);
    for (int i = 0; i < e->nargs; i++) ast_expr_free(e->args[i]);
    free(e->args);
    free(e);
}

ASTExpr* ast_expr_clone(const ASTExpr* e) {
    if (!e) return NULL;
    ASTExpr* c = sv_malloc(sizeof(ASTExpr));
    if (!c) return NULL;
    *c = *e;
    if (e->type == EXPR_STRING) {
        c->str_val = e->str_val ? sv_strdup(e->str_val) : NULL;
        if (e->str_val && !c->str_val) { free(c); return NULL; }
    }
    c->left = c->right = NULL;
    c->args = NULL;
    c->nargs = 0;
    if (c->param && g_preg.on) preg_add(c);       // anche la copia riceverà il valore del suo '?'
    if (c->subq) c->subq->refs++;
    c->win = NULL;
    if (e->win) {
        c->win = sv_calloc(1, sizeof(WindowSpec));
        if (!c->win) { ast_expr_free(c); return NULL; }
        c->win->slot = e->win->slot;
        c->win->frame = e->win->frame; c->win->fs = e->win->fs; c->win->fe = e->win->fe;
        c->win->fs_off = e->win->fs_off; c->win->fe_off = e->win->fe_off;
        c->win->range_time = e->win->range_time;
        for (int i = 0; i < e->win->npart; i++)
            if (!win_add(c->win, false, ast_expr_clone(e->win->part[i]), false)) { ast_expr_free(c); return NULL; }
        for (int i = 0; i < e->win->nord; i++)
            if (!win_add(c->win, true, ast_expr_clone(e->win->ord[i]), e->win->desc[i])) { ast_expr_free(c); return NULL; }
    }
    if (e->left && !(c->left = ast_expr_clone(e->left))) { ast_expr_free(c); return NULL; }
    if (e->right && !(c->right = ast_expr_clone(e->right))) { ast_expr_free(c); return NULL; }
    if (e->nargs > 0) {
        c->args = sv_calloc((size_t)e->nargs, sizeof(ASTExpr*));
        if (!c->args) { ast_expr_free(c); return NULL; }
        for (int i = 0; i < e->nargs; i++) {
            c->args[i] = ast_expr_clone(e->args[i]);
            c->nargs = i + 1;
            if (!c->args[i]) { ast_expr_free(c); return NULL; }
        }
    }
    return c;
}

static void fmt_put(char* out, size_t n, size_t* len, const char* s) {
    size_t l = strlen(s);
    if (*len + 1 >= n) return;
    if (*len + l >= n) l = n - 1 - *len;
    memcpy(out + *len, s, l);
    *len += l;
    out[*len] = '\0';
}

static const char* op_text(OpType op) {
    switch (op) {
        case OP_EQ: return " = ";   case OP_NEQ: return " != "; case OP_LT: return " < ";
        case OP_GT: return " > ";   case OP_LE: return " <= ";  case OP_GE: return " >= ";
        case OP_AND: return " AND "; case OP_OR: return " OR ";
        case OP_PLUS: return " + "; case OP_MINUS: return " - "; case OP_MUL: return " * "; case OP_DIV: return " / ";
        case OP_MOD: return " % ";
        case OP_LIKE: return " LIKE "; case OP_NOT_LIKE: return " NOT LIKE ";
        case OP_ESCAPE: return " ESCAPE ";
        default: return " ? ";
    }
}

static void fmt_rec(const ASTExpr* e, char* out, size_t n, size_t* len, bool top) {
    char buf[600];
    if (!e) { fmt_put(out, n, len, "NULL"); return; }
    switch (e->type) {
        case EXPR_INT:    snprintf(buf, sizeof(buf), "%lld", (long long)e->int_val); fmt_put(out, n, len, buf); break;
        case EXPR_FLOAT:  if (e->col_name[0]) fmt_put(out, n, len, e->col_name);
                          else { snprintf(buf, sizeof(buf), "%.15g", e->float_val); fmt_put(out, n, len, buf); }
                          break;
        case EXPR_NULL:   fmt_put(out, n, len, "NULL"); break;
        case EXPR_STRING: {
            fmt_put(out, n, len, "'");
            for (const char* p = e->str_val ? e->str_val : ""; *p; p++) {
                char one[3] = { *p, 0, 0 };
                if (*p == '\'') { one[1] = '\''; }
                fmt_put(out, n, len, one);
            }
            fmt_put(out, n, len, "'");
            break;
        }
        case EXPR_STAR:
            if (e->table_name[0]) { fmt_put(out, n, len, e->table_name); fmt_put(out, n, len, "."); }
            fmt_put(out, n, len, "*");
            break;
        case EXPR_COLUMN:
            if (e->table_name[0]) { fmt_put(out, n, len, e->table_name); fmt_put(out, n, len, "."); }
            fmt_put(out, n, len, e->col_name);
            break;
        case EXPR_AGG: case EXPR_FUNC: case EXPR_WINDOW:
            // variabili e operatori scritti come funzioni interne: di nuovo nella forma SQL (rileggibile)
            if (e->type == EXPR_FUNC && e->func[0] == '_' && e->func[1] == '_' && e->nargs >= 1) {
                static const char* const OPS[][2] = {
                    { "__BITAND", " & " }, { "__BITOR", " | " }, { "__BITXOR", " ^ " }, { "__SHL", " << " }, { "__SHR", " >> " },
                    { "__NSEQ", " <=> " }, { "__XOR", " XOR " }, { "__PIPES", " || " } };
                const char* f = e->func;
                if ((!strcmp(f, "__UVAR") || !strcmp(f, "__SYSVAR") || !strcmp(f, "__UASSIGN")) && e->args[0]->type == EXPR_STRING) {
                    if (!top && f[2] == 'U' && f[3] == 'A') fmt_put(out, n, len, "(");
                    fmt_put(out, n, len, !strcmp(f, "__SYSVAR") ? "@@" : "@");
                    fmt_put(out, n, len, e->args[0]->str_val ? e->args[0]->str_val : "");
                    if (!strcmp(f, "__UASSIGN") && e->nargs == 2) { fmt_put(out, n, len, " := "); fmt_rec(e->args[1], out, n, len, false); if (!top) fmt_put(out, n, len, ")"); }
                    break;
                }
                if (!strcmp(f, "__TNORM")) { fmt_rec(e->args[0], out, n, len, top); break; }   // conversione di date dell'executor
                if (!strcmp(f, "__BITNOT")) { fmt_put(out, n, len, "~"); fmt_rec(e->args[0], out, n, len, false); break; }
                if (!strcmp(f, "__ISTRUE") || !strcmp(f, "__ISFALSE")) {
                    fmt_rec(e->args[0], out, n, len, false);
                    fmt_put(out, n, len, f[4] == 'T' ? " IS TRUE" : " IS FALSE");
                    break;
                }
                bool done = false;
                for (size_t k = 0; k < sizeof(OPS) / sizeof(OPS[0]) && e->nargs == 2; k++)
                    if (!strcmp(f, OPS[k][0])) {
                        if (!top) fmt_put(out, n, len, "(");
                        fmt_rec(e->args[0], out, n, len, false);
                        fmt_put(out, n, len, OPS[k][1]);
                        fmt_rec(e->args[1], out, n, len, false);
                        if (!top) fmt_put(out, n, len, ")");
                        done = true;
                        break;
                    }
                if (done) break;
            }
            fmt_put(out, n, len, e->func);
            fmt_put(out, n, len, "(");
            if (e->agg_distinct) fmt_put(out, n, len, "DISTINCT ");
            if (e->type == EXPR_AGG && e->nargs == 0) fmt_put(out, n, len, "*");
            for (int i = 0; i < e->nargs; i++) {
                if (i) fmt_put(out, n, len, ", ");
                fmt_rec(e->args[i], out, n, len, true);
            }
            fmt_put(out, n, len, ")");
            if (e->type == EXPR_WINDOW && e->win) {
                fmt_put(out, n, len, " OVER (");
                for (int i = 0; i < e->win->npart; i++) {
                    fmt_put(out, n, len, i ? ", " : "PARTITION BY ");
                    fmt_rec(e->win->part[i], out, n, len, true);
                }
                for (int i = 0; i < e->win->nord; i++) {
                    fmt_put(out, n, len, i ? ", " : (e->win->npart ? " ORDER BY " : "ORDER BY "));
                    fmt_rec(e->win->ord[i], out, n, len, true);
                    if (e->win->desc[i]) fmt_put(out, n, len, " DESC");
                }
                if (e->win->frame) {
                    char fb[96];
                    frame_text(e->win, fb, sizeof(fb));
                    fmt_put(out, n, len, " ");
                    fmt_put(out, n, len, fb);
                }
                fmt_put(out, n, len, ")");
            }
            break;
        case EXPR_SUBQUERY:
            if (e->subkind == SUBQ_EXISTS) fmt_put(out, n, len, "EXISTS ");
            else if (e->subkind != SUBQ_SCALAR) {
                fmt_rec(e->left, out, n, len, false);
                if (e->subkind == SUBQ_ANY && e->op == OP_EQ) fmt_put(out, n, len, " IN ");
                else if (e->subkind == SUBQ_ALL && e->op == OP_NEQ) fmt_put(out, n, len, " NOT IN ");
                else { fmt_put(out, n, len, op_text(e->op)); fmt_put(out, n, len, e->subkind == SUBQ_ANY ? "ANY " : "ALL "); }
            }
            fmt_put(out, n, len, "(SELECT ...)");
            break;
        case EXPR_CASE:
            fmt_put(out, n, len, "CASE ");
            if (e->left) { fmt_rec(e->left, out, n, len, false); fmt_put(out, n, len, " "); }
            for (int i = 0; i + 1 < e->nargs; i += 2) {
                fmt_put(out, n, len, "WHEN ");
                fmt_rec(e->args[i], out, n, len, true);
                fmt_put(out, n, len, " THEN ");
                fmt_rec(e->args[i + 1], out, n, len, true);
                fmt_put(out, n, len, " ");
            }
            if (e->right) { fmt_put(out, n, len, "ELSE "); fmt_rec(e->right, out, n, len, true); fmt_put(out, n, len, " "); }
            fmt_put(out, n, len, "END");
            break;
        case EXPR_UNARY:
            if (e->op == OP_NOT)      { fmt_put(out, n, len, "NOT "); fmt_rec(e->left, out, n, len, false); }
            else if (e->op == OP_NEG) { fmt_put(out, n, len, "-"); fmt_rec(e->left, out, n, len, false); }
            else { fmt_rec(e->left, out, n, len, false); fmt_put(out, n, len, e->op == OP_IS_NULL ? " IS NULL" : " IS NOT NULL"); }
            break;
        case EXPR_BINARY:
            if (!top) fmt_put(out, n, len, "(");
            fmt_rec(e->left, out, n, len, false);
            fmt_put(out, n, len, op_text(e->op));
            fmt_rec(e->right, out, n, len, false);
            if (!top) fmt_put(out, n, len, ")");
            break;
    }
}

void ast_expr_format(const ASTExpr* e, char* out, size_t n) {
    if (!out || n == 0) return;
    size_t len = 0;
    out[0] = '\0';
    fmt_rec(e, out, n, &len, true);
}

static ASTExpr* new_expr(ExprType type) {
    ASTExpr* e = sv_calloc(1, sizeof(ASTExpr));
    if (e) e->type = type;
    return e;
}

static ASTExpr* new_binary(OpType op, ASTExpr* l, ASTExpr* r) {
    if (!l || !r) { ast_expr_free(l); ast_expr_free(r); return NULL; }
    ASTExpr* e = new_expr(EXPR_BINARY);
    if (!e) { ast_expr_free(l); ast_expr_free(r); return NULL; }
    e->op = op; e->left = l; e->right = r;
    e->depth = 1 + (l->depth > r->depth ? l->depth : r->depth);
    return e;
}

static ASTExpr* new_unary(OpType op, ASTExpr* child) {
    if (!child) return NULL;
    ASTExpr* e = new_expr(EXPR_UNARY);
    if (!e) { ast_expr_free(child); return NULL; }
    e->op = op; e->left = child;
    e->depth = 1 + child->depth;
    return e;
}

// combina i termini con op in un albero bilanciato (AND e OR sono associativi): profondità
// logaritmica, così anche migliaia di condizioni o valori in IN restano sotto il limite
static ASTExpr* balanced(OpType op, ASTExpr** terms, int lo, int hi) {
    if (lo == hi) return terms[lo];
    int mid = (lo + hi) / 2;
    ASTExpr* l = balanced(op, terms, lo, mid);
    ASTExpr* r = balanced(op, terms, mid + 1, hi);
    return new_binary(op, l, r);
}

typedef struct { ASTExpr** v; int n, cap; } ExprList;

static bool elist_push(ExprList* l, ASTExpr* e) {
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        ASTExpr** nv = sv_realloc(l->v, sizeof(ASTExpr*) * (size_t)nc);
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = e;
    return true;
}

static void elist_free(ExprList* l) {
    for (int i = 0; i < l->n; i++) ast_expr_free(l->v[i]);
    free(l->v);
}

// lista -> albero bilanciato (la lista viene consumata)
static ASTExpr* elist_combine(ExprList* l, OpType op) {
    ASTExpr* e = l->n ? balanced(op, l->v, 0, l->n - 1) : NULL;
    free(l->v);
    return e;
}

// rifiuta gli alberi troppo profondi (es. 1+1+1+... con migliaia di termini)
static ASTExpr* depth_check(ParserState* ps, ASTExpr* e) {
    if (e && e->depth > MAX_EXPR_DEPTH) {
        parse_fail(ps, "Expression is too complex (more than 128 nested levels)", peek(ps));
        ast_expr_free(e);
        return NULL;
    }
    return e;
}

static bool is_aggregate_name(const char* s) {
    static const char* AGG[] = { "COUNT", "SUM", "AVG", "MIN", "MAX",
        "STDDEV", "STD", "STDDEV_POP", "STDDEV_SAMP", "VARIANCE", "VAR_POP", "VAR_SAMP",
        "BIT_AND", "BIT_OR", "BIT_XOR", "BOOL_AND", "BOOL_OR", "EVERY", "JSON_ARRAYAGG", "JSON_OBJECTAGG" };
    for (size_t i = 0; i < sizeof(AGG) / sizeof(AGG[0]); i++)
        if (strcasecmp(s, AGG[i]) == 0) return true;
    return false;
}

static bool next_is(ParserState* ps, int ahead, TokenType tt) {
    int i = ps->pos + ahead;
    return i < ps->tokens->count && ps->tokens->tokens[i].type == tt;
}

static ASTExpr* parse_expr(ParserState* ps);
static ASTExpr* parse_additive(ParserState* ps);
static ASTExpr* mkfunc2(const char* name, ASTExpr* a, ASTExpr* b);
static bool is_interval(const ASTExpr* e);
static bool peek2_ident(ParserState* ps, const char* w);
static ASTExpr* parse_match(ParserState* ps);
static void parse_window_spec(ParserState* ps, WindowSpec* w);
static ASTExpr* op_call(ParserState* ps, const char* name, ASTExpr* a, ASTExpr* b);
static ASTExpr* json_call(const char* name, ASTExpr* a, ASTExpr* b);


static bool ident_is(ParserState* ps, const char* word);
static bool word_is(ParserState* ps, const char* word);
static bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap);

// testo di un frame: "ROWS BETWEEN 2 PRECEDING AND CURRENT ROW"
void frame_text(const WindowSpec* w, char* buf, size_t n) {
    char b[2][64];
    int k[2] = { w->fs, w->fe };
    int64_t off[2] = { w->fs_off, w->fe_off };
    for (int i = 0; i < 2; i++) {
        switch (k[i]) {
            case FB_UNB_PREC: snprintf(b[i], sizeof(b[i]), "UNBOUNDED PRECEDING"); break;
            case FB_PREC: case FB_FOLL: {
                const char* dir = k[i] == FB_PREC ? "PRECEDING" : "FOLLOWING";
                if (!w->range_time) { snprintf(b[i], sizeof(b[i]), "%lld %s", (long long)off[i], dir); break; }
                static const struct { const char* u; int64_t s; } U[] = { { "WEEK", 604800 }, { "DAY", 86400 }, { "HOUR", 3600 }, { "MINUTE", 60 }, { "SECOND", 1 } };
                size_t u = 0;
                while (u + 1 < sizeof(U) / sizeof(U[0]) && (off[i] % U[u].s)) u++;
                snprintf(b[i], sizeof(b[i]), "INTERVAL %lld %s %s", (long long)(off[i] / U[u].s), U[u].u, dir);
                break;
            }
            case FB_CURRENT:  snprintf(b[i], sizeof(b[i]), "CURRENT ROW"); break;
            default:          snprintf(b[i], sizeof(b[i]), "UNBOUNDED FOLLOWING"); break;
        }
    }
    snprintf(buf, n, "%s BETWEEN %s AND %s", w->frame == FRAME_ROWS ? "ROWS" : "RANGE", b[0], b[1]);
}

// un estremo del frame; end = true per quello dopo AND
static bool parse_frame_bound(ParserState* ps, int* kind, int64_t* off, bool* time) {
    Token t = peek(ps);
    if (ident_is(ps, "INTERVAL") && next_is(ps, 1, TOK_INTEGER)) {   // INTERVAL n unità PRECEDING | FOLLOWING (RANGE su date)
        consume(ps);
        int64_t n = strtoll(consume(ps).text, NULL, 10);
        Token u = consume(ps);
        static const struct { const char* u; int64_t s; } U[] = { { "SECOND", 1 }, { "MINUTE", 60 }, { "HOUR", 3600 },
                                                                   { "DAY", 86400 }, { "WEEK", 604800 } };
        int64_t mult = 0;
        for (size_t i = 0; i < sizeof(U) / sizeof(U[0]); i++)
            if (u.text && (!strcasecmp(u.text, U[i].u) || (!strncasecmp(u.text, U[i].u, strlen(U[i].u)) && toupper((unsigned char)u.text[strlen(U[i].u)]) == 'S' && !u.text[strlen(U[i].u) + 1]))) mult = U[i].s;
        if (!mult) { parse_fail(ps, "Window frame INTERVAL units: SECOND, MINUTE, HOUR, DAY, WEEK", u); return false; }
        *off = n * mult;
        *time = true;
        if (ident_is(ps, "PRECEDING")) { consume(ps); *kind = FB_PREC; return true; }
        if (ident_is(ps, "FOLLOWING")) { consume(ps); *kind = FB_FOLL; return true; }
        parse_fail(ps, "Expected PRECEDING or FOLLOWING after the interval", peek(ps));
        return false;
    }
    if (ident_is(ps, "UNBOUNDED")) {
        consume(ps);
        if (ident_is(ps, "PRECEDING")) { consume(ps); *kind = FB_UNB_PREC; return true; }
        if (ident_is(ps, "FOLLOWING")) { consume(ps); *kind = FB_UNB_FOLL; return true; }
        parse_fail(ps, "Expected PRECEDING or FOLLOWING after UNBOUNDED", peek(ps));
        return false;
    }
    if (ident_is(ps, "CURRENT")) {
        consume(ps);
        if (peek(ps).type != TOK_ROW && !ident_is(ps, "ROW")) { parse_fail(ps, "Expected ROW after CURRENT", peek(ps)); return false; }
        consume(ps);
        *kind = FB_CURRENT;
        return true;
    }
    if (t.type == TOK_INTEGER) {
        consume(ps);
        *off = strtoll(t.text, NULL, 10);
        if (ident_is(ps, "PRECEDING")) { consume(ps); *kind = FB_PREC; return true; }
        if (ident_is(ps, "FOLLOWING")) { consume(ps); *kind = FB_FOLL; return true; }
        parse_fail(ps, "Expected PRECEDING or FOLLOWING after the number of rows", peek(ps));
        return false;
    }
    parse_fail(ps, "Expected UNBOUNDED, CURRENT ROW or a number in the window frame", t);
    return false;
}

// ROWS | RANGE { inizio | BETWEEN inizio AND fine }   (solo inizio: la fine è CURRENT ROW)
static void parse_frame(ParserState* ps, WindowSpec* w) {
    Token t = peek(ps);
    w->frame = ident_is(ps, "ROWS") ? FRAME_ROWS : FRAME_RANGE;
    consume(ps);
    w->fe = FB_CURRENT;
    bool time = false;
    if (match(ps, TOK_BETWEEN)) {
        if (!parse_frame_bound(ps, &w->fs, &w->fs_off, &time)) return;
        if (!match(ps, TOK_AND)) { parse_fail(ps, "Expected AND in the window frame", peek(ps)); return; }
        if (!parse_frame_bound(ps, &w->fe, &w->fe_off, &time)) return;
    } else if (!parse_frame_bound(ps, &w->fs, &w->fs_off, &time)) return;
    w->range_time = time;
    if (w->fs == FB_UNB_FOLL || w->fe == FB_UNB_PREC || w->fs > w->fe)
        parse_fail(ps, "The window frame must start before it ends", t);
    else if (time && w->frame != FRAME_RANGE)
        parse_fail(ps, "INTERVAL offsets need a RANGE frame", t);
}

// all'offset ahead inizia una query (SELECT ... o WITH ...)?
static bool query_starts(ParserState* ps, int ahead) {
    int i = ps->pos + ahead;
    if (i >= ps->tokens->count) return false;
    const Token* t = &ps->tokens->tokens[i];
    return t->type == TOK_SELECT || (t->type == TOK_IDENTIFIER && strcasecmp(t->text, "WITH") == 0);
}

// '(' query ')' -> espressione subquery del tipo indicato (il '(' non è ancora consumato)
static ASTExpr* parse_subquery(ParserState* ps, int kind, OpType op, ASTExpr* left) {
    if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' before the subquery", peek(ps)); ast_expr_free(left); return NULL; }
    if (++ps->depth > MAX_EXPR_DEPTH) {
        parse_fail(ps, "Query is too complex (too many nested subqueries)", peek(ps));
        ps->depth--;
        ast_expr_free(left);
        return NULL;
    }
    ASTNode* q = parse_query(ps);
    ps->depth--;
    if (!q || !ps->result->success) { free_node(q); ast_expr_free(left); return NULL; }
    if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' to close the subquery", peek(ps)); free_node(q); ast_expr_free(left); return NULL; }
    ASTExpr* e = new_expr(EXPR_SUBQUERY);
    SubQuery* sq = sv_calloc(1, sizeof(SubQuery));
    if (!e || !sq) { free(e); free(sq); free_node(q); ast_expr_free(left); parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    sq->node = q;
    sq->refs = 1;
    e->subq = sq;
    e->subkind = kind;
    e->op = op;
    e->left = left;
    e->depth = 1 + (left ? left->depth : 0);
    return e;
}

// CASE [operando] WHEN a THEN b {WHEN ...} [ELSE c] END   (CASE già consumato)
static ASTExpr* parse_case(ParserState* ps) {
    ASTExpr* e = new_expr(EXPR_CASE);
    if (!e) return NULL;
    if (peek(ps).type != TOK_WHEN) {
        e->left = parse_expr(ps);
        if (!e->left) { ast_expr_free(e); return NULL; }
    }
    int cap = 0;
    while (ps->result->success && match(ps, TOK_WHEN)) {
        if (e->nargs + 2 > cap) {
            int nc = cap ? cap * 2 : 8;
            ASTExpr** na = sv_realloc(e->args, sizeof(ASTExpr*) * (size_t)nc);
            if (!na) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            e->args = na;
            cap = nc;
        }
        ASTExpr* w = parse_expr(ps);
        if (!w) break;
        e->args[e->nargs++] = w;
        if (!match(ps, TOK_THEN)) { parse_fail(ps, "Expected THEN in CASE", peek(ps)); break; }
        ASTExpr* t = parse_expr(ps);
        if (!t) { e->args[e->nargs++] = new_expr(EXPR_NULL); break; }
        e->args[e->nargs++] = t;
    }
    if (ps->result->success && e->nargs == 0) parse_fail(ps, "CASE needs at least one WHEN ... THEN", peek(ps));
    if (ps->result->success && match(ps, TOK_ELSE)) e->right = parse_expr(ps);
    if (ps->result->success && !match(ps, TOK_END)) parse_fail(ps, "Expected END to close CASE", peek(ps));
    if (!ps->result->success) { ast_expr_free(e); return NULL; }
    int d = e->left ? e->left->depth : 0;
    if (e->right && e->right->depth > d) d = e->right->depth;
    for (int i = 0; i < e->nargs; i++) if (e->args[i] && e->args[i]->depth > d) d = e->args[i]->depth;
    e->depth = d + 1;
    return e;
}

#define MAX_FUNC_ARGS 32                 // posti iniziali di una lista di argomenti (cresce: args_room)
#define SV_MAX_FUNC_ARGS 65535           // argomenti di una chiamata / valori di una riga (P3.12: erano 32, e
                                         // ORDER BY FIELD(ID, ...40 id...) di WordPress falliva)

#define SV_MAX_ROUTINE_PARAMS 1024        // parametri di una routine / argomenti di CALL (P3.12: erano 32)

// spazio per un argomento in più in *args (capacità *cap, raddoppiata quando serve); false = memoria esaurita
static bool args_room(ASTExpr*** args, int n, int* cap) {
    if (n < *cap) return true;
    int nc = *cap * 2;
    ASTExpr** na = sv_realloc(*args, sizeof(ASTExpr*) * (size_t)nc);
    if (!na) return false;
    memset(na + *cap, 0, sizeof(ASTExpr*) * (size_t)(nc - *cap));
    *args = na;
    *cap = nc;
    return true;
}

// lista di nomi che cresce raddoppiando (DROP TABLE a, b, …; CHECK TABLE a, b, …)
static bool names_push(ParserState* ps, char (**arr)[64], int* n, int* cap, const char* text) {
    if (*n >= 65535) return false;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        char (*na)[64] = sv_realloc(*arr, sizeof(**arr) * (size_t)nc);
        if (!na) return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[*n][0] = '\0';
    copy_text(ps, (*arr)[(*n)++], 64, text);
    return true;
}

// una tabella bersaglio in più per DELETE a, b FROM … (limite: le tabelle di una JOIN)
static bool del_target_push(ParserState* ps, ASTNode* n, Token t) {
    if (n->delete_stmt.num_targets >= SV_MAX_DML_TABLES) {
        char m[60]; snprintf(m, sizeof(m), "Too many tables in DELETE (max %d)", SV_MAX_DML_TABLES);
        parse_fail(ps, m, t);
        return false;
    }
    if (!names_push(ps, &n->delete_stmt.targets, &n->delete_stmt.num_targets, &n->delete_stmt.cap_targets, t.text)) {
        parse_fail(ps, "Out of memory", t);
        return false;
    }
    return true;
}

// nome '(' argomenti ')' -> EXPR_FUNC o EXPR_AGG
static ASTExpr* parse_call(ParserState* ps) {
    Token fn = consume(ps);
    consume(ps);   // '('
    bool agg = is_aggregate_name(fn.text);
    ASTExpr* e = new_expr(agg ? EXPR_AGG : EXPR_FUNC);
    if (!e) return NULL;
    if (strlen(fn.text) >= sizeof(e->func)) { parse_fail(ps, "Unknown function", fn); ast_expr_free(e); return NULL; }
    for (int i = 0; fn.text[i]; i++) e->func[i] = (char)toupper((unsigned char)fn.text[i]);
    if (agg && match(ps, TOK_DISTINCT)) e->agg_distinct = true;
    if (agg && peek(ps).type == TOK_STAR) {
        consume(ps);
        if (strcmp(e->func, "COUNT") != 0 || e->agg_distinct) parse_fail(ps, "Only COUNT accepts *", fn);
        strcpy(e->col_name, "*");
    } else if (peek(ps).type != TOK_RPAREN) {
        e->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
        if (!e->args) { ast_expr_free(e); return NULL; }
        int cap = MAX_FUNC_ARGS;
        do {
            if (e->nargs >= SV_MAX_FUNC_ARGS) { parse_fail(ps, "Too many function arguments (max 65535)", peek(ps)); break; }
            if (!args_room(&e->args, e->nargs, &cap)) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            ASTExpr* a = parse_expr(ps);
            if (!a) break;
            e->args[e->nargs++] = a;
            if (a->depth + 1 > e->depth) e->depth = a->depth + 1;
        } while (ps->result->success && match(ps, TOK_COMMA));
    }
    if (!match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' to close the function call", peek(ps));
    int want = !strcmp(e->func, "JSON_OBJECTAGG") ? 2 : 1;
    bool count_multi = agg && e->agg_distinct && !strcmp(e->func, "COUNT") && e->nargs > 1;   // COUNT(DISTINCT a, b)
    if (agg && !count_multi && e->nargs != (strcmp(e->col_name, "*") == 0 ? 0 : want))
        parse_fail(ps, want == 2 ? "JSON_OBJECTAGG takes a key and a value" : "Aggregate functions take exactly one argument", fn);
    if (!ps->result->success) { ast_expr_free(e); return NULL; }
    // aggregato FILTER (WHERE condizione): conta / somma solo le righe che la soddisfano
    if (agg && ident_is(ps, "FILTER") && next_is(ps, 1, TOK_LPAREN)) {
        consume(ps); consume(ps);
        if (!match(ps, TOK_WHERE)) { parse_fail(ps, "Expected WHERE in FILTER", peek(ps)); ast_expr_free(e); return NULL; }
        ASTExpr* cond = parse_expr(ps);
        if (!cond || !match(ps, TOK_RPAREN)) { if (ps->result->success) parse_fail(ps, "Expected ')' after FILTER", peek(ps)); ast_expr_free(cond); ast_expr_free(e); return NULL; }
        ASTExpr* cs = new_expr(EXPR_CASE);
        ASTExpr** ca = cs ? sv_calloc(2, sizeof(ASTExpr*)) : NULL;
        if (!ca) { free(cs); ast_expr_free(cond); ast_expr_free(e); return NULL; }
        bool star = !strcmp(e->col_name, "*");
        ASTExpr* val = star ? new_expr(EXPR_INT) : e->args[0];
        if (star && val) val->int_val = 1;
        ca[0] = cond; ca[1] = val;
        cs->args = ca; cs->nargs = 2;
        cs->depth = (cond->depth > (val ? val->depth : 0) ? cond->depth : (val ? val->depth : 0)) + 1;
        if (star) {
            e->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
            if (!e->args) { ast_expr_free(cs); ast_expr_free(e); return NULL; }
            e->col_name[0] = '\0';
            e->nargs = 1;
        }
        e->args[0] = cs;
        if (cs->depth + 1 > e->depth) e->depth = cs->depth + 1;
    }
    if (ident_is(ps, "OVER")) {                       // funzione finestra
        consume(ps);
        WindowSpec* w = sv_calloc(1, sizeof(WindowSpec));
        if (!w) { ast_expr_free(e); parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
        e->win = w;
        e->type = EXPR_WINDOW;
        if (peek(ps).type == TOK_IDENTIFIER) {         // OVER nome (clausola WINDOW)
            copy_text(ps, w->ref, sizeof(w->ref), consume(ps).text);
            return e;
        }
        if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after OVER", peek(ps)); ast_expr_free(e); return NULL; }
        parse_window_spec(ps, w);
        if (!ps->result->success) { ast_expr_free(e); return NULL; }
    }
    return e;
}

// corpo di OVER ( ... ) dopo '(': [PARTITION BY ...] [ORDER BY ...] [frame] ')'
static void parse_window_spec(ParserState* ps, WindowSpec* w) {
    {
        if (ident_is(ps, "PARTITION")) {
            consume(ps);
            expect(ps, TOK_BY);
            do {
                if (w->npart >= SV_MAX_ORDER) {
                    char m[64]; snprintf(m, sizeof(m), "Too many PARTITION BY expressions (max %d)", SV_MAX_ORDER);
                    parse_fail(ps, m, peek(ps)); break;
                }
                ASTExpr* x = parse_expr(ps);
                if (!x) break;
                if (!win_add(w, false, x, false)) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            } while (ps->result->success && match(ps, TOK_COMMA));
        }
        if (ps->result->success && match(ps, TOK_ORDER)) {
            expect(ps, TOK_BY);
            do {
                if (w->nord >= SV_MAX_ORDER) {
                    char m[64]; snprintf(m, sizeof(m), "Too many ORDER BY expressions in OVER (max %d)", SV_MAX_ORDER);
                    parse_fail(ps, m, peek(ps)); break;
                }
                ASTExpr* x = parse_expr(ps);
                if (!x) break;
                bool desc = match(ps, TOK_DESC);
                if (!desc) match(ps, TOK_ASC);
                if (!win_add(w, true, x, desc)) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            } while (ps->result->success && match(ps, TOK_COMMA));
        }
        if (ps->result->success && (ident_is(ps, "ROWS") || ident_is(ps, "RANGE"))) parse_frame(ps, w);
        if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' to close OVER", peek(ps));
    }
}


// funzione con due argomenti già analizzati (NULL se manca memoria: gli argomenti vengono liberati)
static ASTExpr* mkfunc2(const char* name, ASTExpr* a, ASTExpr* b) {
    ASTExpr* f = new_expr(EXPR_FUNC);
    if (!f || !a || !b) { ast_expr_free(f); ast_expr_free(a); ast_expr_free(b); return NULL; }
    sv_strlcpy(f->func, sizeof(f->func), name);
    f->args = sv_calloc(2, sizeof(ASTExpr*));
    if (!f->args) { ast_expr_free(f); ast_expr_free(a); ast_expr_free(b); return NULL; }
    f->args[0] = a;
    f->args[1] = b;
    f->nargs = 2;
    f->depth = (a->depth > b->depth ? a->depth : b->depth) + 1;
    return f;
}

// aggiunge un terzo argomento a una funzione di mkfunc2
static ASTExpr* add_arg(ASTExpr* f, ASTExpr* x) {
    if (!f || !x) { ast_expr_free(f); ast_expr_free(x); return NULL; }
    ASTExpr** na = sv_realloc(f->args, (size_t)(f->nargs + 1) * sizeof(ASTExpr*));
    if (!na) { ast_expr_free(f); ast_expr_free(x); return NULL; }
    f->args = na;
    f->args[f->nargs++] = x;
    if (x->depth + 1 > f->depth) f->depth = x->depth + 1;
    return f;
}

static ASTExpr* mkstr(const char* text) {
    ASTExpr* e = new_expr(EXPR_STRING);
    if (e && !(e->str_val = sv_strdup(text))) { free(e); return NULL; }
    return e;
}

static bool is_interval(const ASTExpr* e) { return e->type == EXPR_FUNC && !strcmp(e->func, "__INTERVAL"); }

// unità di INTERVAL / EXTRACT / TIMESTAMPDIFF (DAY, HOUR, DAY_HOUR, ...): testo maiuscolo
static bool parse_unit(ParserState* ps, char* out, size_t n) {
    Token u = consume(ps);
    if (u.type != TOK_IDENTIFIER && u.type != TOK_STRING) { parse_fail(ps, "Expected a time unit (DAY, HOUR, ...)", u); return false; }
    copy_text(ps, out, n, u.text);
    for (char* q = out; *q; q++) *q = (char)toupper((unsigned char)*q);
    return true;
}

static ASTExpr* parse_unary(ParserState* ps);

// forme di MySQL con parole chiave fra gli argomenti; NULL (posizione invariata) se non è una di queste
// parole che parse_special_form tratta (le altre non ci entrano: ogni identificatore, anche un nome di colonna, faceva
// una trentina di strcasecmp, il 5 % di una ricerca per chiave). Tenere allineata con i confronti qui sotto
static bool special_word(const char* w) {
    if (w[0] == '_' || ((w[0] == 'N' || w[0] == 'n') && !w[1])) return true;   // introduttori: _utf8mb4'x', N'x'
    static const struct { const char* s; unsigned char l; } W[] = {
        { "NEXT", 4 }, { "CURRENT_TIMESTAMP", 17 }, { "CURRENT_DATE", 12 }, { "CURRENT_TIME", 12 }, { "LOCALTIME", 9 },
        { "LOCALTIMESTAMP", 14 }, { "UTC_TIMESTAMP", 13 }, { "UTC_DATE", 8 }, { "UTC_TIME", 8 }, { "CURRENT_USER", 12 },
        { "DATE", 4 }, { "TIME", 4 }, { "TIMESTAMP", 9 }, { "BINARY", 6 }, { "INTERVAL", 8 }, { "CAST", 4 }, { "CONVERT", 7 },
        { "EXTRACT", 7 }, { "TIMESTAMPDIFF", 13 }, { "TIMESTAMPADD", 12 }, { "POSITION", 8 }, { "TRIM", 4 },
        { "SUBSTRING", 9 }, { "SUBSTR", 6 }, { "MID", 3 }, { "OVERLAY", 7 }, { "STRING_AGG", 10 }, { "LISTAGG", 7 },
        { "GROUP_CONCAT", 12 },
    };
    size_t l = strlen(w);
    for (size_t i = 0; i < sizeof(W) / sizeof(W[0]); i++) if (W[i].l == l && !strcasecmp(w, W[i].s)) return true;
    return false;
}

static ASTExpr* parse_special_form(ParserState* ps) {
    Token t = peek(ps);
    if (t.type != TOK_IDENTIFIER || !t.text) return NULL;
    const char* w = t.text;
    if (!special_word(w)) return NULL;
    bool call = next_is(ps, 1, TOK_LPAREN);
    // NEXT VALUE FOR s (standard / SQL Server) = NEXTVAL('s')
    if (!strcasecmp(w, "NEXT") && peek2_ident(ps, "VALUE") && next_is(ps, 2, TOK_FOR)) {
        consume(ps); consume(ps); consume(ps);
        Token sn = consume(ps);
        if (sn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the sequence name after NEXT VALUE FOR", sn); return NULL; }
        return json_call("NEXTVAL", mkstr(sn.text), NULL);
    }

    static const char* const NOW_WORDS[] = { "CURRENT_TIMESTAMP", "CURRENT_DATE", "CURRENT_TIME", "LOCALTIME", "LOCALTIMESTAMP",
                                             "UTC_TIMESTAMP", "UTC_DATE", "UTC_TIME", "CURRENT_USER" };
    if (!call) {
        for (size_t i = 0; i < sizeof(NOW_WORDS) / sizeof(NOW_WORDS[0]); i++)
            if (!strcasecmp(w, NOW_WORDS[i])) {
                consume(ps);
                ASTExpr* f = new_expr(EXPR_FUNC);
                if (f) sv_strlcpy(f->func, sizeof(f->func), NOW_WORDS[i]);
                return f;
            }
        // _utf8mb4'x', N'x' (stringa "nazionale"), X'41' resta un testo: introduttori di MySQL
        if ((w[0] == '_' || ((w[0] == 'N' || w[0] == 'n') && !w[1])) && next_is(ps, 1, TOK_STRING)) { consume(ps); Token st = consume(ps); return mkstr(st.text); }
        if ((!strcasecmp(w, "DATE") || !strcasecmp(w, "TIME") || !strcasecmp(w, "TIMESTAMP")) && next_is(ps, 1, TOK_STRING)) {
            consume(ps); Token st = consume(ps); return mkstr(st.text);
        }
        if (!strcasecmp(w, "BINARY") && !next_is(ps, 1, TOK_COMMA) && !next_is(ps, 1, TOK_RPAREN) && !next_is(ps, 1, TOK_EOF)) {
            consume(ps);                                     // BINARY x: confronti che distinguono maiuscole e minuscole
            ASTExpr* v = parse_unary(ps);
            return v ? mkfunc2("__COLLATE", v, mkstr("binary")) : NULL;
        }
        if (!strcasecmp(w, "INTERVAL") && !next_is(ps, 1, TOK_COMMA) && !next_is(ps, 1, TOK_RPAREN) && !next_is(ps, 1, TOK_EOF)) {
            consume(ps);
            ASTExpr* v = parse_unary(ps);
            char unit[32];
            if (!v || !parse_unit(ps, unit, sizeof(unit))) { ast_expr_free(v); return NULL; }
            return mkfunc2("__INTERVAL", v, mkstr(unit));
        }
        return NULL;
    }
    if (!strcasecmp(w, "CAST") || !strcasecmp(w, "CONVERT")) {   // CAST(x AS tipo), CONVERT(x, tipo), CONVERT(x USING cs)
        bool cast = !strcasecmp(w, "CAST");
        consume(ps); consume(ps);
        ASTExpr* v = parse_expr(ps);
        if (!v) return NULL;
        if (!cast && ident_is(ps, "USING")) {
            consume(ps); consume(ps);
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); ast_expr_free(v); return NULL; }
            return v;
        }
        if (cast ? !match(ps, TOK_AS) : !match(ps, TOK_COMMA)) {
            parse_fail(ps, cast ? "Expected AS in CAST" : "Expected ',' in CONVERT", peek(ps));
            ast_expr_free(v);
            return NULL;
        }
        char ty[64] = "";
        size_t tl = 0;
        int depth = 0;
        while (peek(ps).type != TOK_EOF && (depth > 0 || peek(ps).type != TOK_RPAREN)) {   // tipo, anche DECIMAL(10,2)
            Token x = consume(ps);
            if (x.type == TOK_LPAREN) depth++;
            if (x.type == TOK_RPAREN) depth--;
            const char* txt = x.type == TOK_LPAREN ? "(" : x.type == TOK_RPAREN ? ")" : x.type == TOK_COMMA ? "," : x.text ? x.text : "";
            bool space = tl > 0 && x.type != TOK_LPAREN && x.type != TOK_RPAREN && x.type != TOK_COMMA && ty[tl - 1] != '(' && ty[tl - 1] != ',';
            int k = snprintf(ty + tl, sizeof(ty) - tl, "%s%s", space ? " " : "", txt);
            if (k > 0) tl += (size_t)k;
            if (tl >= sizeof(ty)) tl = sizeof(ty) - 1;
        }
        if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); ast_expr_free(v); return NULL; }
        for (char* q = ty; *q; q++) *q = (char)toupper((unsigned char)*q);
        return mkfunc2("CAST", v, mkstr(ty));
    }
    if (!strcasecmp(w, "EXTRACT")) {                            // EXTRACT(unità FROM data)
        consume(ps); consume(ps);
        char unit[32];
        if (!parse_unit(ps, unit, sizeof(unit))) return NULL;
        if (!match(ps, TOK_FROM)) { parse_fail(ps, "Expected FROM in EXTRACT", peek(ps)); return NULL; }
        ASTExpr* v = parse_expr(ps);
        if (!v) return NULL;
        if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); ast_expr_free(v); return NULL; }
        return mkfunc2("EXTRACT", mkstr(unit), v);
    }
    if (!strcasecmp(w, "TIMESTAMPDIFF") || !strcasecmp(w, "TIMESTAMPADD")) {   // TIMESTAMPDIFF(unità, a, b)
        bool diff = !strcasecmp(w, "TIMESTAMPDIFF");
        consume(ps); consume(ps);
        char unit[32];
        if (!parse_unit(ps, unit, sizeof(unit))) return NULL;
        if (!match(ps, TOK_COMMA)) { parse_fail(ps, "Expected ','", peek(ps)); return NULL; }
        ASTExpr* a = parse_expr(ps);
        if (!a) return NULL;
        if (!match(ps, TOK_COMMA)) { ast_expr_free(a); parse_fail(ps, "Expected ','", peek(ps)); return NULL; }
        ASTExpr* b = parse_expr(ps);
        if (!b) { ast_expr_free(a); return NULL; }
        if (!match(ps, TOK_RPAREN)) { ast_expr_free(a); ast_expr_free(b); parse_fail(ps, "Expected ')'", peek(ps)); return NULL; }
        if (!diff) return mkfunc2("DATE_ADD", b, mkfunc2("__INTERVAL", a, mkstr(unit)));
        return add_arg(mkfunc2("TIMESTAMPDIFF", a, b), mkstr(unit));
    }
    if (!strcasecmp(w, "POSITION")) {                           // POSITION(sub IN s)
        int save = ps->pos;
        consume(ps); consume(ps);
        ASTExpr* a = parse_additive(ps);
        if (!a || !match(ps, TOK_IN)) { ast_expr_free(a); ps->pos = save; return NULL; }
        ASTExpr* b = parse_expr(ps);
        if (!b) { ast_expr_free(a); return NULL; }
        if (!match(ps, TOK_RPAREN)) { ast_expr_free(a); ast_expr_free(b); parse_fail(ps, "Expected ')'", peek(ps)); return NULL; }
        return mkfunc2("LOCATE", a, b);
    }
    if (!strcasecmp(w, "TRIM")) {                               // TRIM([LEADING|TRAILING|BOTH] [x] FROM s) / TRIM(s)
        consume(ps); consume(ps);
        char mode[12] = "BOTH";
        bool kw = false;
        if (ident_is(ps, "LEADING") || ident_is(ps, "TRAILING") || ident_is(ps, "BOTH")) {
            Token m = consume(ps);
            copy_text(ps, mode, sizeof(mode), m.text);
            for (char* q = mode; *q; q++) *q = (char)toupper((unsigned char)*q);
            kw = true;
        }
        ASTExpr* rem = NULL;
        ASTExpr* str = NULL;
        if (kw && match(ps, TOK_FROM)) str = parse_expr(ps);
        else {
            ASTExpr* first = parse_expr(ps);
            if (!first) return NULL;
            if (match(ps, TOK_FROM)) { rem = first; str = parse_expr(ps); }
            else str = first;
        }
        if (!str || !match(ps, TOK_RPAREN)) {
            ast_expr_free(rem); ast_expr_free(str);
            if (ps->result->success) parse_fail(ps, "Expected ')' to close TRIM", peek(ps));
            return NULL;
        }
        if (!rem && !kw) {
            ASTExpr* f = new_expr(EXPR_FUNC);
            if (!f) { ast_expr_free(str); return NULL; }
            snprintf(f->func, sizeof(f->func), "TRIM");
            f->args = sv_calloc(1, sizeof(ASTExpr*));
            if (!f->args) { ast_expr_free(f); ast_expr_free(str); return NULL; }
            f->args[0] = str; f->nargs = 1; f->depth = str->depth + 1;
            return f;
        }
        return add_arg(mkfunc2("TRIM_EX", str, rem ? rem : mkstr(" ")), mkstr(mode));
    }
    if (!strcasecmp(w, "SUBSTRING") || !strcasecmp(w, "SUBSTR") || !strcasecmp(w, "MID")) {   // SUBSTRING(s FROM a [FOR b])
        int save = ps->pos;
        consume(ps); consume(ps);
        ASTExpr* s0 = parse_expr(ps);
        if (!s0) return NULL;
        if (!match(ps, TOK_FROM)) {                            // forma con le virgole: parse_call (MID = SUBSTRING)
            ast_expr_free(s0);
            ps->pos = save;
            if (!strcasecmp(w, "MID")) {
                consume(ps); consume(ps);
                ASTExpr* f = new_expr(EXPR_FUNC);
                if (!f) return NULL;
                snprintf(f->func, sizeof(f->func), "SUBSTRING");
                f->args = sv_calloc(3, sizeof(ASTExpr*));
                if (!f->args) { ast_expr_free(f); return NULL; }
                do {
                    if (f->nargs >= 3) { parse_fail(ps, "MID takes 2 or 3 arguments", peek(ps)); break; }
                    ASTExpr* a = parse_expr(ps);
                    if (!a) break;
                    f->args[f->nargs++] = a;
                    if (a->depth + 1 > f->depth) f->depth = a->depth + 1;
                } while (match(ps, TOK_COMMA));
                if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')'", peek(ps));
                if (!ps->result->success) { ast_expr_free(f); return NULL; }
                return f;
            }
            return NULL;
        }
        ASTExpr* a = parse_expr(ps);
        ASTExpr* b = NULL;
        if (a && word_is(ps, "FOR")) { consume(ps); b = parse_expr(ps); }
        if (!a || !match(ps, TOK_RPAREN)) {
            ast_expr_free(s0); ast_expr_free(a); ast_expr_free(b);
            if (ps->result->success) parse_fail(ps, "Expected ')'", peek(ps));
            return NULL;
        }
        ASTExpr* f = mkfunc2("SUBSTRING", s0, a);
        return b ? add_arg(f, b) : f;
    }
    // OVERLAY(s PLACING r FROM n [FOR m]) (standard)
    if (!strcasecmp(w, "OVERLAY") && next_is(ps, 1, TOK_LPAREN)) {
        int save = ps->pos;
        consume(ps); consume(ps);
        ASTExpr* s0 = parse_expr(ps);
        if (!s0 || !ident_is(ps, "PLACING")) { ast_expr_free(s0); ps->pos = save; ps->result->success = true; ps->result->error[0] = '\0'; return NULL; }
        consume(ps);
        ASTExpr* r = parse_expr(ps);
        ASTExpr* from = NULL;
        ASTExpr* len = NULL;
        if (r && match(ps, TOK_FROM)) from = parse_expr(ps);
        if (from && match(ps, TOK_FOR)) len = parse_expr(ps);
        if (!from || !match(ps, TOK_RPAREN)) {
            if (ps->result->success) parse_fail(ps, "Expected OVERLAY(text PLACING text FROM n [FOR m])", peek(ps));
            ast_expr_free(s0); ast_expr_free(r); ast_expr_free(from); ast_expr_free(len);
            return NULL;
        }
        ASTExpr* fn = json_call("OVERLAY", s0, r);
        fn = add_arg(fn, from);
        return len ? add_arg(fn, len) : fn;
    }
    // STRING_AGG(e, sep [ORDER BY ...]) (PostgreSQL / SQL Server) e LISTAGG(e [, sep]) [WITHIN GROUP (ORDER BY ...)]
    // (standard, Oracle): come GROUP_CONCAT
    if (!strcasecmp(w, "STRING_AGG") || !strcasecmp(w, "LISTAGG")) {
        bool lst = !strcasecmp(w, "LISTAGG");
        consume(ps); consume(ps);
        ASTExpr* e = new_expr(EXPR_AGG);
        if (!e) return NULL;
        snprintf(e->func, sizeof(e->func), "GROUP_CONCAT");
        if (match(ps, TOK_DISTINCT)) e->agg_distinct = true;
        e->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
        if (!e->args) { ast_expr_free(e); return NULL; }
        ASTExpr* v = parse_expr(ps);
        if (!v) { ast_expr_free(e); return NULL; }
        e->args[e->nargs++] = v;
        char sep[128] = "";
        if (match(ps, TOK_COMMA)) {
            Token st = consume(ps);
            if (st.type != TOK_STRING) { parse_fail(ps, "Expected a quoted separator", st); ast_expr_free(e); return NULL; }
            copy_text(ps, sep, sizeof(sep), st.text);
        } else if (!lst) { parse_fail(ps, "STRING_AGG needs a separator", peek(ps)); ast_expr_free(e); return NULL; }
        char flags[MAX_FUNC_ARGS + 1] = "";
        int no = 0;
        bool within = false;
        if (ps->result->success && peek(ps).type != TOK_ORDER && !match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); ast_expr_free(e); return NULL; }
        else if (peek(ps).type != TOK_ORDER) within = lst && ident_is(ps, "WITHIN");
        if (within) {                                              // WITHIN GROUP (ORDER BY ...)
            consume(ps);
            if (peek(ps).type != TOK_GROUP || !next_is(ps, 1, TOK_LPAREN)) { parse_fail(ps, "Expected WITHIN GROUP (ORDER BY ...)", peek(ps)); ast_expr_free(e); return NULL; }
            consume(ps); consume(ps);
        }
        if (match(ps, TOK_ORDER)) {
            expect(ps, TOK_BY);
            do {
                if (e->nargs >= MAX_FUNC_ARGS - 1) { parse_fail(ps, "Too many ORDER BY keys", peek(ps)); break; }
                ASTExpr* a = parse_expr(ps);
                if (!a) break;
                e->args[e->nargs++] = a;
                char d = 'A';
                if (match(ps, TOK_DESC)) d = 'D'; else match(ps, TOK_ASC);
                flags[no++] = d;
                flags[no] = '\0';
            } while (ps->result->success && match(ps, TOK_COMMA));
            if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')'", peek(ps));
        }
        if (!ps->result->success) { ast_expr_free(e); return NULL; }
        ASTExpr* se = mkstr(sep);
        if (!se) { ast_expr_free(e); return NULL; }
        e->args[e->nargs++] = se;
        snprintf(e->col_name, sizeof(e->col_name), "#gc 1 %d %s", no, flags);
        for (int i = 0; i < e->nargs; i++) if (e->args[i]->depth + 1 > e->depth) e->depth = e->args[i]->depth + 1;
        return e;
    }
    if (!strcasecmp(w, "GROUP_CONCAT")) {                       // GROUP_CONCAT([DISTINCT] e, ... [ORDER BY ...] [SEPARATOR 's'])
        consume(ps); consume(ps);
        ASTExpr* e = new_expr(EXPR_AGG);
        if (!e) return NULL;
        snprintf(e->func, sizeof(e->func), "GROUP_CONCAT");
        if (match(ps, TOK_DISTINCT)) e->agg_distinct = true;
        e->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
        if (!e->args) { ast_expr_free(e); return NULL; }
        int nv = 0, no = 0;
        char flags[MAX_FUNC_ARGS + 1] = "";
        do {
            if (e->nargs >= MAX_FUNC_ARGS - 2) { parse_fail(ps, "Too many GROUP_CONCAT arguments", peek(ps)); break; }
            ASTExpr* a = parse_expr(ps);
            if (!a) break;
            e->args[e->nargs++] = a;
            nv++;
        } while (ps->result->success && match(ps, TOK_COMMA));
        if (ps->result->success && match(ps, TOK_ORDER)) {
            expect(ps, TOK_BY);
            do {
                if (e->nargs >= MAX_FUNC_ARGS - 1) { parse_fail(ps, "Too many ORDER BY keys", peek(ps)); break; }
                ASTExpr* a = parse_expr(ps);
                if (!a) break;
                e->args[e->nargs++] = a;
                char d = 'A';
                if (match(ps, TOK_DESC)) d = 'D'; else match(ps, TOK_ASC);
                flags[no++] = d;
                flags[no] = '\0';
            } while (ps->result->success && match(ps, TOK_COMMA));
        }
        char sep[128] = ",";
        if (ps->result->success && ident_is(ps, "SEPARATOR")) {
            consume(ps);
            Token st = consume(ps);
            if (st.type != TOK_STRING) parse_fail(ps, "Expected a quoted SEPARATOR", st);
            else copy_text(ps, sep, sizeof(sep), st.text);
        }
        if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' to close GROUP_CONCAT", peek(ps));
        if (!ps->result->success) { ast_expr_free(e); return NULL; }
        ASTExpr* se = mkstr(sep);
        if (!se) { ast_expr_free(e); return NULL; }
        e->args[e->nargs++] = se;
        snprintf(e->col_name, sizeof(e->col_name), "#gc %d %d %s", nv, no, flags);   // valori, chiavi, ASC/DESC
        for (int i = 0; i < e->nargs; i++) if (e->args[i]->depth + 1 > e->depth) e->depth = e->args[i]->depth + 1;
        return e;
    }
    return NULL;
}

static ASTExpr* parse_primary(ParserState* ps) {
    Token t = peek(ps);
    ASTExpr* e = NULL;
    switch (t.type) {
        case TOK_INTEGER: {
            consume(ps);
            errno = 0;
            long long v = strtoll(t.text, NULL, 10);
            if (errno == ERANGE) {   // oltre 64 bit: numero decimale esatto (P1.9; 18446744073709551615 per UNSIGNED)
                e = new_expr(EXPR_FLOAT);
                if (e) { e->float_val = strtod(t.text, NULL); if (strlen(t.text) < sizeof(e->col_name)) sv_strlcpy(e->col_name, sizeof(e->col_name), t.text); }
            } else {
                e = new_expr(EXPR_INT);
                if (e) e->int_val = v;
            }
            return e;
        }
        case TOK_FLOAT:
            // 0.10 è un DECIMAL esatto, come in MySQL (col_name = il testo); con l'esponente (1e5) è un double
            consume(ps);
            e = new_expr(EXPR_FLOAT);
            if (e) {
                e->float_val = strtod(t.text, NULL);
                if (!strpbrk(t.text, "eE") && strlen(t.text) + 1 < sizeof(e->col_name)) {
                    // .5 -> 0.5 e 5. -> 5, come li mostra MySQL (prima il testo restava com'era scritto)
                    snprintf(e->col_name, sizeof(e->col_name), "%s%s", t.text[0] == '.' ? "0" : "", t.text);
                    size_t l = strlen(e->col_name);
                    if (l > 1 && e->col_name[l - 1] == '.') e->col_name[l - 1] = '\0';
                }
            }
            return e;
        case TOK_STRING:
            consume(ps);
            e = new_expr(EXPR_STRING);
            if (e && !(e->str_val = sv_strdup(t.text))) { free(e); e = NULL; parse_fail(ps, "Out of memory", t); }
            return e;
        case TOK_NULL:    consume(ps); return new_expr(EXPR_NULL);
        case TOK_PARAM: {
            if (!g_preg.on) { parse_fail(ps, "'?' placeholders work only in prepared statements", t); return NULL; }
            int ord = 1;                                         // numero del '?' nel testo, da 1
            for (int i = 0; i < ps->pos; i++) if (ps->tokens->tokens[i].type == TOK_PARAM) ord++;
            consume(ps);
            e = new_expr(EXPR_NULL);
            if (e) { e->param = ord; preg_add(e); }
            return e;
        }
        case TOK_EXISTS:
            consume(ps);
            return parse_subquery(ps, SUBQ_EXISTS, OP_EQ, NULL);
        case TOK_CASE:
            consume(ps);
            return parse_case(ps);
        case TOK_LPAREN: {
            if (query_starts(ps, 1)) return parse_subquery(ps, SUBQ_SCALAR, OP_EQ, NULL);
            consume(ps);
            e = parse_expr(ps);
            if (e && peek(ps).type == TOK_COMMA) {          // (a, b, ...): valore di riga (confronti e IN)
                ASTExpr* row = new_expr(EXPR_FUNC);
                if (!row || !(row->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*)))) { free(row); ast_expr_free(e); return NULL; }
                snprintf(row->func, sizeof(row->func), "__ROW");
                row->args[row->nargs++] = e;
                int rcap = MAX_FUNC_ARGS;
                while (ps->result->success && match(ps, TOK_COMMA)) {
                    if (row->nargs >= SV_MAX_FUNC_ARGS) { parse_fail(ps, "Too many values in a row (max 65535)", peek(ps)); break; }
                    if (!args_room(&row->args, row->nargs, &rcap)) { parse_fail(ps, "Out of memory", peek(ps)); break; }
                    ASTExpr* x = parse_expr(ps);
                    if (!x) break;
                    row->args[row->nargs++] = x;
                }
                for (int i = 0; i < row->nargs; i++) if (row->args[i]->depth + 1 > row->depth) row->depth = row->args[i]->depth + 1;
                e = row;
            }
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); ast_expr_free(e); return NULL; }
            return e;
        }
        case TOK_DATABASE:                                       // DATABASE() (come MySQL)
            if (next_is(ps, 1, TOK_LPAREN)) return parse_call(ps);
            break;
        case TOK_VALUES:                                         // VALUES(col) in ON DUPLICATE KEY UPDATE
        case TOK_TRUNCATE:                                       // TRUNCATE(x, d)
        case TOK_INSERT:                                         // INSERT(str, pos, len, new)
            if (next_is(ps, 1, TOK_LPAREN)) return parse_call(ps);
            break;
        case TOK_IDENTIFIER: case TOK_LEFT: case TOK_RIGHT:   // LEFT(...)/RIGHT(...) sono funzioni
            if (t.type == TOK_IDENTIFIER && t.text[0] == '@') {
                // @x: variabile di sessione (@x := espr la assegna e vale il nuovo valore); @@x: di sistema
                consume(ps);
                bool sys = t.text[1] == '@';
                ASTExpr* nm = new_expr(EXPR_STRING);
                if (!nm || !(nm->str_val = sv_strdup(t.text + (sys ? 2 : 1)))) { ast_expr_free(nm); parse_fail(ps, "Out of memory", t); return NULL; }
                if (!sys && match(ps, TOK_ASSIGN)) return op_call(ps, "__UASSIGN", nm, parse_expr(ps));
                return depth_check(ps, json_call(sys ? "__SYSVAR" : "__UVAR", nm, NULL));
            }
            if (t.type == TOK_IDENTIFIER && next_is(ps, 1, TOK_LPAREN) && !strcasecmp(t.text, "MATCH")) return parse_match(ps);
            if (t.type == TOK_IDENTIFIER) {
                ASTExpr* sp = parse_special_form(ps);
                if (sp || !ps->result->success) return sp;
            }
            if (next_is(ps, 1, TOK_LPAREN)) return parse_call(ps);
            if (t.type != TOK_IDENTIFIER) break;
            e = new_expr(EXPR_COLUMN);
            if (!e) return NULL;
            consume(ps);
            if (match(ps, TOK_DOT)) {
                Token c = consume(ps);
                if (c.type == TOK_STAR) { parse_fail(ps, "table.* is only allowed in the SELECT list", c); ast_expr_free(e); return NULL; }
                if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name after '.'", c); ast_expr_free(e); return NULL; }
                if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) {   // db.tabella.colonna
                    consume(ps);
                    Token col = consume(ps);
                    t = c;                               // (il database l'ha già dato il nome della tabella)
                    c = col;
                }
                if (!strcasecmp(c.text, "NEXTVAL") || !strcasecmp(c.text, "CURRVAL")) {   // s.NEXTVAL (Oracle)
                    ast_expr_free(e);
                    return json_call(!strcasecmp(c.text, "NEXTVAL") ? "NEXTVAL" : "CURRVAL", mkstr(t.text), NULL);
                }
                copy_text(ps, e->table_name, sizeof(e->table_name), t.text);
                copy_text(ps, e->col_name, sizeof(e->col_name), c.text);
            } else {
                copy_text(ps, e->col_name, sizeof(e->col_name), t.text);
            }
            return e;
        default:
            break;
    }
    parse_fail(ps, "Expected a value or a column", t);
    if (t.type != TOK_EOF) consume(ps);
    return NULL;
}

// MATCH(c1, c2, ...) AGAINST('parole' [IN NATURAL LANGUAGE MODE | IN BOOLEAN MODE | WITH QUERY EXPANSION])
// -> funzione MATCH_AGAINST(c1, ..., testo, modo)  (modo 1 = BOOLEAN)
static ASTExpr* parse_match(ParserState* ps) {
    consume(ps);
    consume(ps);                                          // MATCH (
    ASTExpr* f = new_expr(EXPR_FUNC);
    if (!f) return NULL;
    snprintf(f->func, sizeof(f->func), "MATCH_AGAINST");
    f->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
    if (!f->args) { ast_expr_free(f); parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    do {
        if (f->nargs >= 16) { parse_fail(ps, "Too many columns in MATCH (max 16)", peek(ps)); ast_expr_free(f); return NULL; }
        ASTExpr* c = parse_primary(ps);
        if (!c) { ast_expr_free(f); return NULL; }
        f->args[f->nargs++] = c;
    } while (match(ps, TOK_COMMA));
    if (!expect(ps, TOK_RPAREN) || !ident_is(ps, "AGAINST")) {
        if (ps->result->success) parse_fail(ps, "Expected AGAINST after MATCH (...)", peek(ps));
        ast_expr_free(f);
        return NULL;
    }
    consume(ps);
    if (!expect(ps, TOK_LPAREN)) { ast_expr_free(f); return NULL; }
    ASTExpr* q = parse_additive(ps);
    if (!q) { ast_expr_free(f); return NULL; }
    f->args[f->nargs++] = q;
    int mode = 0;
    if (match(ps, TOK_IN)) {
        if (peek(ps).text && !strcasecmp(peek(ps).text, "BOOLEAN")) { consume(ps); mode = 1; }
        else if (ident_is(ps, "NATURAL")) { consume(ps); if (ident_is(ps, "LANGUAGE")) consume(ps); }
        else { parse_fail(ps, "Expected BOOLEAN MODE or NATURAL LANGUAGE MODE", peek(ps)); ast_expr_free(f); return NULL; }
        if (!ident_is(ps, "MODE")) { parse_fail(ps, "Expected MODE", peek(ps)); ast_expr_free(f); return NULL; }
        consume(ps);
    }
    if (ident_is(ps, "WITH")) {                           // WITH QUERY EXPANSION: accettato, come la ricerca normale
        consume(ps);
        if (!ident_is(ps, "QUERY")) { parse_fail(ps, "Expected QUERY EXPANSION", peek(ps)); ast_expr_free(f); return NULL; }
        consume(ps);
        if (ident_is(ps, "EXPANSION")) consume(ps);
    }
    if (!expect(ps, TOK_RPAREN)) { ast_expr_free(f); return NULL; }
    ASTExpr* m = new_expr(EXPR_INT);
    if (!m) { ast_expr_free(f); return NULL; }
    m->int_val = mode;
    f->args[f->nargs++] = m;
    f->depth = 2;
    return f;
}

static ASTExpr* parse_unary(ParserState* ps) {
    // la ricorsione (parentesi, meno unari, argomenti) è limitata: una query costruita apposta
    // con migliaia di livelli esaurirebbe lo stack
    if (++ps->depth > MAX_EXPR_DEPTH) {
        parse_fail(ps, "Expression is too complex (more than 128 nested levels)", peek(ps));
        ps->depth--;
        return NULL;
    }
    ASTExpr* e;
    if (match(ps, TOK_MINUS))     e = new_unary(OP_NEG, parse_unary(ps));
    else if (match(ps, TOK_PLUS)) e = parse_unary(ps);
    else if (match(ps, TOK_TILDE)) e = op_call(ps, "__BITNOT", parse_unary(ps), NULL);   // ~x
    else                          e = parse_primary(ps);
    // x COLLATE nome (MySQL): la collation di x nei confronti, in LIKE e nell'ordinamento
    while (e && ps->result->success && ident_is(ps, "COLLATE") && (next_is(ps, 1, TOK_IDENTIFIER) || next_is(ps, 1, TOK_STRING))) {
        consume(ps);
        Token cn = consume(ps);
        e = mkfunc2("__COLLATE", e, mkstr(cn.text));
    }
    ps->depth--;
    return depth_check(ps, e);
}

static ASTExpr* parse_multiplicative(ParserState* ps) {
    ASTExpr* e = parse_unary(ps);
    while (e && ps->result->success) {
        OpType op;
        if (match(ps, TOK_CARET)) { e = op_call(ps, "__BITXOR", e, parse_unary(ps)); continue; }   // a ^ b
        if (match(ps, TOK_STAR))       op = OP_MUL;
        else if (match(ps, TOK_SLASH)) op = OP_DIV;
        else if (match(ps, TOK_PERCENT)) op = OP_MOD;
        else if (ident_is(ps, "DIV") || ident_is(ps, "MOD")) {   // a DIV b (divisione intera), a MOD b
            bool div = ident_is(ps, "DIV");
            consume(ps);
            ASTExpr* f = new_expr(EXPR_FUNC);
            ASTExpr* r = parse_unary(ps);
            if (!f || !r) { ast_expr_free(f); ast_expr_free(r); ast_expr_free(e); return NULL; }
            sv_strlcpy(f->func, sizeof(f->func), div ? "INTDIV" : "MOD");
            f->args = sv_calloc(2, sizeof(ASTExpr*));
            if (!f->args) { ast_expr_free(f); ast_expr_free(r); ast_expr_free(e); return NULL; }
            f->args[0] = e; f->args[1] = r; f->nargs = 2;
            f->depth = (e->depth > r->depth ? e->depth : r->depth) + 1;
            e = depth_check(ps, f);
            continue;
        }
        else break;
        e = depth_check(ps, new_binary(op, e, parse_unary(ps)));
    }
    return e;
}

// a -> '$.x' = JSON_EXTRACT(a, '$.x'); a ->> '$.x' = JSON_UNQUOTE(JSON_EXTRACT(...)) (come MySQL)
static ASTExpr* json_call(const char* name, ASTExpr* a, ASTExpr* b) {
    ASTExpr* f = new_expr(EXPR_FUNC);
    if (!f) { ast_expr_free(a); ast_expr_free(b); return NULL; }
    sv_strlcpy(f->func, sizeof(f->func), name);
    f->args = sv_calloc(MAX_FUNC_ARGS, sizeof(ASTExpr*));
    if (!f->args) { ast_expr_free(f); ast_expr_free(a); ast_expr_free(b); return NULL; }
    f->args[f->nargs++] = a;
    if (b) f->args[f->nargs++] = b;
    f->depth = 1 + (a ? a->depth : 0) + (b ? b->depth : 0);
    return f;
}

static bool adjacent(ParserState* ps, int ahead) {           // token ahead subito dopo il precedente
    int i = ps->pos + ahead;
    if (i <= 0 || i >= ps->tokens->count) return false;
    const Token* a = &ps->tokens->tokens[i - 1], *b = &ps->tokens->tokens[i];
    return a->line == b->line && b->col == a->col;      // col del lexer conta solo gli spazi
}

static ASTExpr* parse_additive(ParserState* ps) {
    ASTExpr* e = parse_multiplicative(ps);
    while (e && ps->result->success) {
        if (peek(ps).type == TOK_MINUS && (next_is(ps, 1, TOK_GT) || next_is(ps, 1, TOK_SHR)) && adjacent(ps, 1)) {
            consume(ps);
            bool unquote = peek(ps).type == TOK_SHR;           // ->> (il lexer legge >> come un token solo)
            consume(ps);
            if (!unquote && peek(ps).type == TOK_GT && adjacent(ps, 0)) { unquote = true; consume(ps); }
            ASTExpr* path = parse_multiplicative(ps);
            if (!path) { ast_expr_free(e); return NULL; }
            e = json_call("JSON_EXTRACT", e, path);
            if (e && unquote) e = json_call("JSON_UNQUOTE", e, NULL);
            continue;
        }
        if (match(ps, TOK_PIPES)) {                    // a || b: concatenazione (standard); OR in modalità MySQL
            e = op_call(ps, "__PIPES", e, parse_multiplicative(ps));
            continue;
        }
        OpType op;
        if (match(ps, TOK_PLUS))       op = OP_PLUS;
        else if (match(ps, TOK_MINUS)) op = OP_MINUS;
        else break;
        ASTExpr* r = parse_multiplicative(ps);
        // data + INTERVAL n unità  ->  DATE_ADD(data, ...)   (anche INTERVAL n unità + data)
        if (r && is_interval(r)) { e = depth_check(ps, mkfunc2(op == OP_PLUS ? "DATE_ADD" : "DATE_SUB", e, r)); continue; }
        if (e && is_interval(e) && op == OP_PLUS) { e = depth_check(ps, mkfunc2("DATE_ADD", r, e)); continue; }
        e = depth_check(ps, new_binary(op, e, r));
    }
    return e;
}

// funzione interna con uno o due argomenti (operatori di MySQL: bit a bit, <=>, XOR, ||, IS TRUE)
static ASTExpr* op_call(ParserState* ps, const char* name, ASTExpr* a, ASTExpr* b) {
    if (!a || (b == NULL && strcmp(name, "__BITNOT") && strcmp(name, "__ISTRUE") && strcmp(name, "__ISFALSE"))) {
        ast_expr_free(a); ast_expr_free(b);
        return NULL;
    }
    return depth_check(ps, json_call(name, a, b));
}

static bool is_row(const ASTExpr* e) { return e && e->type == EXPR_FUNC && !strcmp(e->func, "__ROW"); }

// confronto, anche fra valori di riga: (a, b) = (x, y) -> a = x AND b = y; <> -> NOT (...)
static ASTExpr* row_or_binary(ParserState* ps, OpType op, ASTExpr* l, ASTExpr* r) {
    if (!l || !r || (!is_row(l) && !is_row(r))) return new_binary(op, l, r);
    if (!is_row(l) || !is_row(r) || l->nargs != r->nargs || (op != OP_EQ && op != OP_NEQ)) {
        parse_fail(ps, "Row values can be compared with = and <> (or IN) only, with the same number of values", peek(ps));
        ast_expr_free(l); ast_expr_free(r);
        return NULL;
    }
    ASTExpr* acc = NULL;
    for (int i = 0; i < l->nargs; i++) {
        ASTExpr* eq = new_binary(OP_EQ, l->args[i], r->args[i]);
        l->args[i] = r->args[i] = NULL;
        acc = acc ? new_binary(OP_AND, acc, eq) : eq;
    }
    ast_expr_free(l); ast_expr_free(r);
    return op == OP_NEQ ? new_unary(OP_NOT, acc) : acc;
}

// a | b, a & b, a << b, a >> b (MySQL): sopra + e -, sotto i confronti
static ASTExpr* parse_shift(ParserState* ps) {
    ASTExpr* e = parse_additive(ps);
    while (e && ps->result->success) {
        if (match(ps, TOK_SHL)) e = op_call(ps, "__SHL", e, parse_additive(ps));
        else if (match(ps, TOK_SHR)) e = op_call(ps, "__SHR", e, parse_additive(ps));
        else break;
    }
    return e;
}
static ASTExpr* parse_bitand(ParserState* ps) {
    ASTExpr* e = parse_shift(ps);
    while (e && ps->result->success && match(ps, TOK_AMP)) e = op_call(ps, "__BITAND", e, parse_shift(ps));
    return e;
}
static ASTExpr* parse_bitor(ParserState* ps) {
    ASTExpr* e = parse_bitand(ps);
    while (e && ps->result->success && match(ps, TOK_PIPE)) e = op_call(ps, "__BITOR", e, parse_bitand(ps));
    return e;
}

static ASTExpr* parse_predicate(ParserState* ps) {
    ASTExpr* left = parse_bitor(ps);
    if (!left) return NULL;

    if (match(ps, TOK_IS)) {
        bool neg = match(ps, TOK_NOT);
        // IS [NOT] TRUE / FALSE (il lexer li legge come 1 / 0) / UNKNOWN / DISTINCT FROM x
        if (peek(ps).type == TOK_INTEGER && (!strcmp(peek(ps).text, "1") || !strcmp(peek(ps).text, "0"))) {
            bool t = !strcmp(consume(ps).text, "1");
            ASTExpr* f = op_call(ps, t ? "__ISTRUE" : "__ISFALSE", left, NULL);
            return neg && f ? new_unary(OP_NOT, f) : f;
        }
        if (ident_is(ps, "UNKNOWN")) { consume(ps); return new_unary(neg ? OP_IS_NOT_NULL : OP_IS_NULL, left); }
        if (match(ps, TOK_DISTINCT)) {
            if (!match(ps, TOK_FROM)) { parse_fail(ps, "Expected FROM after IS DISTINCT", peek(ps)); ast_expr_free(left); return NULL; }
            ASTExpr* f = op_call(ps, "__NSEQ", left, parse_bitor(ps));
            return !neg && f ? new_unary(OP_NOT, f) : f;
        }
        if (!match(ps, TOK_NULL)) { parse_fail(ps, "Expected NULL, TRUE, FALSE, UNKNOWN or DISTINCT FROM after IS", peek(ps)); ast_expr_free(left); return NULL; }
        return new_unary(neg ? OP_IS_NOT_NULL : OP_IS_NULL, left);
    }
    if (match(ps, TOK_NSEQ)) return op_call(ps, "__NSEQ", left, parse_bitor(ps));     // a <=> b
    bool neg = match(ps, TOK_NOT);
    if (match(ps, TOK_LIKE)) {
        ASTExpr* pat = parse_bitor(ps);
        if (pat && ident_is(ps, "ESCAPE")) {      // a LIKE p ESCAPE 'c'
            consume(ps);
            ASTExpr* esc = parse_bitor(ps);
            if (esc && esc->type == EXPR_STRING && esc->str_val && strlen(esc->str_val) != 1) {
                parse_fail(ps, "ESCAPE needs a single character", peek(ps));
                ast_expr_free(left); ast_expr_free(pat); ast_expr_free(esc);
                return NULL;
            }
            pat = new_binary(OP_ESCAPE, pat, esc);
        }
        return new_binary(neg ? OP_NOT_LIKE : OP_LIKE, left, pat);
    }
    if (ident_is(ps, "REGEXP") || ident_is(ps, "RLIKE")) {        // x [NOT] REGEXP p
        consume(ps);
        ASTExpr* pat = parse_bitor(ps);
        ASTExpr* f = new_expr(EXPR_FUNC);
        if (!pat || !f) { ast_expr_free(pat); ast_expr_free(f); ast_expr_free(left); return NULL; }
        snprintf(f->func, sizeof(f->func), "REGEXP_LIKE");
        f->args = sv_calloc(2, sizeof(ASTExpr*));
        if (!f->args) { ast_expr_free(pat); ast_expr_free(f); ast_expr_free(left); return NULL; }
        f->args[0] = left; f->args[1] = pat; f->nargs = 2;
        f->depth = (left->depth > pat->depth ? left->depth : pat->depth) + 1;
        return neg ? new_unary(OP_NOT, f) : f;
    }
    if (match(ps, TOK_BETWEEN)) {
        // x BETWEEN a AND b  ->  x >= a AND x <= b   (NOT: x < a OR x > b)
        ASTExpr* lo = parse_bitor(ps);
        if (!match(ps, TOK_AND)) { parse_fail(ps, "Expected AND in BETWEEN", peek(ps)); ast_expr_free(left); ast_expr_free(lo); return NULL; }
        ASTExpr* hi = parse_bitor(ps);
        ASTExpr* left2 = ast_expr_clone(left);
        if (neg) return new_binary(OP_OR, new_binary(OP_LT, left, lo), new_binary(OP_GT, left2, hi));
        return new_binary(OP_AND, new_binary(OP_GE, left, lo), new_binary(OP_LE, left2, hi));
    }
    if (match(ps, TOK_IN)) {
        // x IN (a, b)  ->  x = a OR x = b      (NOT IN: x != a AND x != b)
        if (peek(ps).type == TOK_LPAREN && query_starts(ps, 1))     // IN (SELECT ...)
            return parse_subquery(ps, neg ? SUBQ_ALL : SUBQ_ANY, neg ? OP_NEQ : OP_EQ, left);
        if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after IN", peek(ps)); ast_expr_free(left); return NULL; }
        ExprList terms = {0};
        bool ok = true;
        do {
            ASTExpr* v = parse_expr(ps);
            if (!v) { ok = false; break; }
            ASTExpr* cmp = row_or_binary(ps, neg ? OP_NEQ : OP_EQ, ast_expr_clone(left), v);
            if (!cmp || !elist_push(&terms, cmp)) { ast_expr_free(cmp); ok = false; break; }
        } while (ps->result->success && match(ps, TOK_COMMA));
        ast_expr_free(left);
        if (ok && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' to close the IN list", peek(ps));
        if (!ok || !ps->result->success) { elist_free(&terms); if (ps->result->success) parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
        return depth_check(ps, elist_combine(&terms, neg ? OP_AND : OP_OR));
    }
    if (neg) { parse_fail(ps, "Expected LIKE, BETWEEN or IN after NOT", peek(ps)); ast_expr_free(left); return NULL; }

    OpType op;
    if      (match(ps, TOK_EQ))  op = OP_EQ;
    else if (match(ps, TOK_NEQ)) op = OP_NEQ;
    else if (match(ps, TOK_LT))  op = OP_LT;
    else if (match(ps, TOK_GT))  op = OP_GT;
    else if (match(ps, TOK_LE))  op = OP_LE;
    else if (match(ps, TOK_GE))  op = OP_GE;
    else return left;                                   // espressione senza confronto
    // op ANY / SOME / ALL (SELECT ...)
    bool quant_all = peek(ps).type == TOK_ALL;
    if ((quant_all || ident_is(ps, "ANY") || ident_is(ps, "SOME")) && next_is(ps, 1, TOK_LPAREN)) {
        consume(ps);
        if (!query_starts(ps, 1)) { parse_fail(ps, "ANY / ALL need a subquery", peek(ps)); ast_expr_free(left); return NULL; }
        return parse_subquery(ps, quant_all ? SUBQ_ALL : SUBQ_ANY, op, left);
    }
    return row_or_binary(ps, op, left, parse_bitor(ps));
}

static ASTExpr* parse_not(ParserState* ps) {
    if (match(ps, TOK_NOT)) {
        if (++ps->depth > MAX_EXPR_DEPTH) {
            parse_fail(ps, "Expression is too complex (more than 128 nested levels)", peek(ps));
            ps->depth--;
            return NULL;
        }
        ASTExpr* e = depth_check(ps, new_unary(OP_NOT, parse_not(ps)));
        ps->depth--;
        return e;
    }
    return parse_predicate(ps);
}

static ASTExpr* parse_and(ParserState* ps) {
    ASTExpr* first = parse_not(ps);                   // caso comune: un solo termine, nessuna lista
    if (!first || !ps->result->success || (peek(ps).type != TOK_AND && peek(ps).type != TOK_AMPAMP)) {
        if (!ps->result->success) { ast_expr_free(first); return NULL; }
        return first;
    }
    ExprList terms = {0};
    if (!elist_push(&terms, first)) { ast_expr_free(first); return NULL; }
    if (!match(ps, TOK_AND)) match(ps, TOK_AMPAMP);
    do {
        ASTExpr* e = parse_not(ps);
        if (!e || !elist_push(&terms, e)) { ast_expr_free(e); elist_free(&terms); return NULL; }
    } while (ps->result->success && (match(ps, TOK_AND) || match(ps, TOK_AMPAMP)));
    if (!ps->result->success) { elist_free(&terms); return NULL; }
    return depth_check(ps, elist_combine(&terms, OP_AND));
}

// a XOR b (MySQL): fra AND e OR
static ASTExpr* parse_xor(ParserState* ps) {
    ASTExpr* e = parse_and(ps);
    while (e && ps->result->success && ident_is(ps, "XOR")) { consume(ps); e = op_call(ps, "__XOR", e, parse_and(ps)); }
    return e;
}

static ASTExpr* parse_expr(ParserState* ps) {
    ASTExpr* first = parse_xor(ps);                   // caso comune: un solo termine, nessuna lista
    if (!first || !ps->result->success || peek(ps).type != TOK_OR) {
        if (!ps->result->success) { ast_expr_free(first); return NULL; }
        return first;
    }
    ExprList terms = {0};
    if (!elist_push(&terms, first)) { ast_expr_free(first); return NULL; }
    match(ps, TOK_OR);
    do {
        ASTExpr* e = parse_xor(ps);
        if (!e || !elist_push(&terms, e)) { ast_expr_free(e); elist_free(&terms); return NULL; }
    } while (ps->result->success && match(ps, TOK_OR));
    if (!ps->result->success) { elist_free(&terms); return NULL; }
    return depth_check(ps, elist_combine(&terms, OP_OR));
}

// identificatore con quel nome (parole come INNER/OUTER/CROSS non sono keyword del lexer)
static bool ident_is(ParserState* ps, const char* word) {
    Token t = peek(ps);
    return t.type == TOK_IDENTIFIER && strcasecmp(t.text, word) == 0;
}

// la parola corrente è word, anche se il lexer la considera una parola chiave (FOR, ...)
static bool word_is(ParserState* ps, const char* word) {
    Token t = peek(ps);
    // (TOK_EOF porta il testo dell'ultima parola: "ALTER EVENT e DISABLE" ripeteva DISABLE all'infinito)
    return t.text && t.type != TOK_STRING && t.type != TOK_EOF && strcasecmp(t.text, word) == 0;
}

// parole che dopo un nome di tabella non possono essere un alias
static bool alias_forbidden(ParserState* ps) {
    static const char* const W[] = { "INNER", "CROSS", "OUTER", "OFFSET", "INTERSECT", "EXCEPT", "MINUS", "NATURAL", "FULL", "USING", "WINDOW", "WITH" };   // WITH: ... WITH CHECK OPTION delle viste
    for (size_t i = 0; i < sizeof(W) / sizeof(W[0]); i++) if (ident_is(ps, W[i])) return true;
    return false;
}

// MySQL: USE | FORCE | IGNORE {INDEX | KEY} [FOR JOIN | ORDER BY | GROUP BY] (indici): accettati, il piano lo
// sceglie comunque SegVault
static bool index_hint_here(ParserState* ps) {
    return (peek(ps).type == TOK_USE || ident_is(ps, "FORCE") || ident_is(ps, "IGNORE")) &&
           (next_is(ps, 1, TOK_INDEX) || next_is(ps, 1, TOK_KEY));
}
static void skip_index_hints(ParserState* ps) {
    while (ps->result->success && index_hint_here(ps)) {
        consume(ps); consume(ps);
        if (match(ps, TOK_FOR)) { if (!match(ps, TOK_JOIN)) { consume(ps); match(ps, TOK_BY); } }
        if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after USE / FORCE / IGNORE INDEX", peek(ps)); return; }
        while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps);
        match(ps, TOK_RPAREN);
    }
}

// [AS] alias dopo un nome di tabella
static void parse_table_alias(ParserState* ps, char* alias, size_t cap) {
    bool as = match(ps, TOK_AS);
    Token t = peek(ps);
    if (t.type != TOK_IDENTIFIER || alias_forbidden(ps) || (!as && index_hint_here(ps))) {
        if (as) parse_fail(ps, "Expected an alias after AS", t);
        skip_index_hints(ps);
        return;
    }
    consume(ps);
    copy_text(ps, alias, cap, t.text);
    skip_index_hints(ps);
}

// [AS] alias dopo una tabella derivata: obbligatorio in SQL standard, qui facoltativo
// (VALUES (a, b), (c, d)): una SELECT di costanti per riga, unite con UNION ALL (colonne column1, column2, ...)
static ASTNode* parse_values_rows(ParserState* ps) {
    consume(ps);                                         // VALUES
    ASTNode* head = NULL;
    ASTNode* tail = NULL;
    int width = -1;
    do {
        if (ident_is(ps, "ROW")) consume(ps);            // VALUES ROW(1, 2) di MySQL
        else if (peek(ps).type == TOK_ROW) consume(ps);
        if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' in VALUES", peek(ps)); break; }
        ASTNode* r = sv_calloc(1, sizeof(ASTNode));
        if (!r) { parse_fail(ps, "Out of memory", peek(ps)); break; }
        r->type = NODE_SELECT;
        do {
            ASTExpr* e = parse_expr(ps);
            if (!e) break;
            int k = r->select_stmt.num_cols;
            if (!ast_select_push(r, e)) { ast_expr_free(e); parse_fail(ps, "Too many values in a VALUES row (max 1024)", peek(ps)); break; }
            snprintf(e->alias, sizeof(e->alias), "column%d", k + 1);
        } while (ps->result->success && match(ps, TOK_COMMA));
        if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the VALUES row", peek(ps));
        if (ps->result->success && width >= 0 && r->select_stmt.num_cols != width) parse_fail(ps, "All VALUES rows need the same number of values", peek(ps));
        width = r->select_stmt.num_cols;
        if (!head) head = r;
        else { tail->select_stmt.set_op = SETOP_UNION; tail->select_stmt.set_all = true; tail->select_stmt.set_next = r; }
        tail = r;
    } while (ps->result->success && match(ps, TOK_COMMA));
    return head;
}

// alias(colonne) di una tabella derivata: nomi delle colonne della sua SELECT
static void derived_col_names(ParserState* ps, ASTNode* q) {
    if (!match(ps, TOK_LPAREN)) return;
    int k = 0;
    do {
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; }
        if (q && q->type == NODE_SELECT && k < q->select_stmt.num_cols && q->select_stmt.columns[k]->type != EXPR_STAR)
            copy_text(ps, q->select_stmt.columns[k]->alias, sizeof(q->select_stmt.columns[k]->alias), c.text);
        else if (q && q->type == NODE_SELECT) { parse_fail(ps, "More column names than columns in the subquery", c); return; }
        k++;
    } while (match(ps, TOK_COMMA));
    if (!match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the column names", peek(ps));
}

static ASTNode* parse_derived(ParserState* ps, char* name, size_t cap) {
    consume(ps);   // '('
    if (++ps->depth > MAX_EXPR_DEPTH) { parse_fail(ps, "Query is too complex", peek(ps)); ps->depth--; return NULL; }
    ASTNode* q = peek(ps).type == TOK_VALUES ? parse_values_rows(ps) : parse_query(ps);
    ps->depth--;
    if (!ps->result->success) return q;
    if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the subquery in FROM", peek(ps)); return q; }
    char alias[64] = "";
    parse_table_alias(ps, alias, sizeof(alias));
    if (alias[0] && peek(ps).type == TOK_LPAREN) derived_col_names(ps, q);
    copy_text(ps, name, cap, alias[0] ? alias : "subquery");
    return q;
}

static void tf_free(TableFunc* t);

static bool strcasestr_ascii(const char* h, const char* nd) {
    size_t n = strlen(nd);
    for (; *h; h++) if (!strncasecmp(h, nd, n)) return true;
    return false;
}

static bool tf_here(ParserState* ps) {
    return (ident_is(ps, "JSON_TABLE") || ident_is(ps, "GENERATE_SERIES")) && next_is(ps, 1, TOK_LPAREN);
}

// [NULL | ERROR | DEFAULT 'valore'] ON EMPTY, poi lo stesso ON ERROR (in qualunque ordine)
static void parse_tf_on(ParserState* ps, TFCol* c) {
    for (int k = 0; k < 2 && ps->result->success; k++) {
        int mode; char v[256] = "";
        if (match(ps, TOK_NULL)) mode = TFE_NULL;
        else if (ident_is(ps, "ERROR") && next_is(ps, 1, TOK_ON)) { consume(ps); mode = TFE_ERROR; }
        else if (ident_is(ps, "DEFAULT")) {
            consume(ps);
            Token d = consume(ps);
            bool neg = false;
            if (d.type == TOK_MINUS) { neg = true; d = consume(ps); }
            if (d.type != TOK_STRING && d.type != TOK_INTEGER && d.type != TOK_FLOAT) { parse_fail(ps, "Expected a constant after DEFAULT", d); return; }
            snprintf(v, sizeof(v), "%s%s", neg ? "-" : "", d.text);
            mode = TFE_DEFAULT;
        } else return;
        if (!match(ps, TOK_ON)) { parse_fail(ps, "Expected ON EMPTY or ON ERROR", peek(ps)); return; }
        if (ident_is(ps, "EMPTY")) { c->on_empty = mode; sv_strlcpy(c->def_empty, sizeof(c->def_empty), v); }
        else if (ident_is(ps, "ERROR")) { c->on_error = mode; sv_strlcpy(c->def_error, sizeof(c->def_error), v); }
        else { parse_fail(ps, "Expected ON EMPTY or ON ERROR", peek(ps)); return; }
        consume(ps);
    }
}

// COLUMNS ( ... ) dopo la '(': colonne e NESTED [PATH] 'p' COLUMNS (...), appiattite in t->cols
static void parse_tf_columns(ParserState* ps, TableFunc* t, int depth) {
    if (depth > 16) { parse_fail(ps, "NESTED PATH nested too deeply", peek(ps)); return; }
    do {
        TFCol* nc = sv_realloc(t->cols, sizeof(TFCol) * (size_t)(t->ncols + 1));
        if (!nc) { parse_fail(ps, "Out of memory", peek(ps)); return; }
        t->cols = nc;
        int ci = t->ncols++;
        TFCol* c = &t->cols[ci];
        memset(c, 0, sizeof(*c));
        if (ident_is(ps, "NESTED")) {
            consume(ps);
            if (ident_is(ps, "PATH")) consume(ps);
            Token pt = consume(ps);
            if (pt.type != TOK_STRING) { parse_fail(ps, "Expected a quoted path after NESTED PATH", pt); return; }
            c->kind = TFC_NESTED;
            copy_text(ps, c->path, sizeof(c->path), pt.text);
            if (!ident_is(ps, "COLUMNS") || !next_is(ps, 1, TOK_LPAREN)) { parse_fail(ps, "Expected COLUMNS (...) after NESTED PATH", peek(ps)); return; }
            consume(ps); consume(ps);
            parse_tf_columns(ps, t, depth + 1);
            t->cols[ci].nend = t->ncols;                  // t->cols può essere stato spostato
            continue;
        }
        Token cn = consume(ps);
        if (cn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in COLUMNS", cn); return; }
        copy_text(ps, c->name, sizeof(c->name), cn.text);
        c->out = t->nout++;
        if (match(ps, TOK_FOR)) {
            if (!ident_is(ps, "ORDINALITY")) { parse_fail(ps, "Expected FOR ORDINALITY", peek(ps)); return; }
            consume(ps);
            c->kind = TFC_ORDINALITY;
            snprintf(c->def.type, sizeof(c->def.type), "BIGINT");
        } else {
            c->def.nullable = true;
            if (!parse_type_spec(ps, &c->def)) { if (ps->result->success) parse_fail(ps, "Expected the column type", peek(ps)); return; }
            if (match(ps, TOK_EXISTS)) c->kind = TFC_EXISTS;
            if (!ident_is(ps, "PATH")) { parse_fail(ps, "Expected PATH 'path' for the column", peek(ps)); return; }
            consume(ps);
            Token pt = consume(ps);
            if (pt.type != TOK_STRING) { parse_fail(ps, "Expected a quoted path", pt); return; }
            copy_text(ps, c->path, sizeof(c->path), pt.text);
            if (c->kind == TFC_PATH) parse_tf_on(ps, c);
        }
    } while (ps->result->success && match(ps, TOK_COMMA));
    if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after COLUMNS", peek(ps));
}

// JSON_TABLE(doc, 'percorso' COLUMNS (nome tipo PATH 'p' | nome FOR ORDINALITY | nome tipo EXISTS PATH 'p', ...))
// GENERATE_SERIES(da, a [, passo]); poi [AS] alias [(colonne)]
static TableFunc* parse_table_func(ParserState* ps, char* alias, size_t acap) {
    TableFunc* t = sv_calloc(1, sizeof(TableFunc));
    if (!t) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    Token fn = consume(ps);
    for (int i = 0; fn.text[i] && i < 31; i++) t->func[i] = (char)toupper((unsigned char)fn.text[i]);
    consume(ps);                                          // '('
    bool json = !strcmp(t->func, "JSON_TABLE");
    do {
        if (t->nargs >= 4) { parse_fail(ps, "Too many arguments", peek(ps)); break; }
        ASTExpr* a = parse_expr(ps);
        if (!a) break;
        t->args[t->nargs++] = a;
    } while (ps->result->success && !(json && ident_is(ps, "COLUMNS")) && match(ps, TOK_COMMA));
    if (ps->result->success && json) {
        if (t->nargs != 2 || !ident_is(ps, "COLUMNS") || !next_is(ps, 1, TOK_LPAREN)) { parse_fail(ps, "Expected JSON_TABLE(doc, 'path' COLUMNS (...))", peek(ps)); }
        else {
            consume(ps); consume(ps);                       // COLUMNS (
            parse_tf_columns(ps, t, 0);
        }
    }
    if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the table function", peek(ps));
    if (ps->result->success && !json && (t->nargs < 2 || t->nargs > 3)) parse_fail(ps, "GENERATE_SERIES(start, stop [, step])", fn);
    if (!ps->result->success) { tf_free(t); return NULL; }
    char a[64] = "";
    parse_table_alias(ps, a, sizeof(a));
    if (a[0] && match(ps, TOK_LPAREN)) {                  // alias(colonne)
        do {
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); break; }
            if (t->ncolnames >= SV_MAX_COLUMNS) {             // (P3.12: oltre 8 diceva "Expected a column name")
                char m[60]; snprintf(m, sizeof(m), "Too many column names (max %d)", SV_MAX_COLUMNS);
                parse_fail(ps, m, c); break;
            }
            if (!names_push(ps, &t->colnames, &t->ncolnames, &t->cap_colnames, c.text)) { parse_fail(ps, "Out of memory", c); break; }
        } while (match(ps, TOK_COMMA));
        if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')'", peek(ps));
    }
    if (!ps->result->success) { tf_free(t); return NULL; }
    if (a[0]) copy_text(ps, alias, acap, a);
    else { sv_strlcpy(alias, acap, json ? "json_table" : "generate_series"); for (char* q = alias; *q; q++) *q = (char)tolower((unsigned char)*q); }
    return t;
}

// SELECT [DISTINCT] colonne [FROM ...] [WHERE] [GROUP BY] [HAVING]  (senza ORDER BY / LIMIT)
// FROM con le sue sorgenti e i JOIN (dopo la parola FROM)
static void parse_from_clause(ParserState* ps, ASTNode* n) {
    // FROM fonte [[AS] alias] { , fonte [[AS] alias]
    //   | [INNER | CROSS | LEFT [OUTER] | RIGHT [OUTER]] JOIN fonte [[AS] alias] [ON condizione] }
    // fonte := tabella | vista | '(' SELECT ... ')'
    if (peek(ps).type == TOK_LPAREN && (query_starts(ps, 1) || next_is(ps, 1, TOK_VALUES))) {
        n->select_stmt.from_sub = parse_derived(ps, n->select_stmt.table_name, sizeof(n->select_stmt.table_name));
        memcpy(n->select_stmt.table_alias, n->select_stmt.table_name, sizeof(n->select_stmt.table_alias));
    } else if (tf_here(ps)) {                              // FROM JSON_TABLE(...) / GENERATE_SERIES(...)
        n->select_stmt.from_tf = parse_table_func(ps, n->select_stmt.table_name, sizeof(n->select_stmt.table_name));
        memcpy(n->select_stmt.table_alias, n->select_stmt.table_name, sizeof(n->select_stmt.table_alias));
    } else {
        Token first = table_tok(ps);
        if (first.type != TOK_IDENTIFIER) parse_fail(ps, "Expected a table name after FROM", first);
        copy_text(ps, n->select_stmt.table_name, sizeof(n->select_stmt.table_name), first.text);
        sv_strlcpy(n->select_stmt.table_db, sizeof(n->select_stmt.table_db), ps->tok_db);
        parse_table_alias(ps, n->select_stmt.table_alias, sizeof(n->select_stmt.table_alias));
    }

    while (ps->result->success) {
        JoinType jt;
        bool on_allowed = true;
        bool natural = false;
        if (ident_is(ps, "NATURAL")) { consume(ps); natural = true; }
        bool apply = false;                               // CROSS APPLY / OUTER APPLY (SQL Server) = JOIN LATERAL ... ON TRUE
        if (!natural && match(ps, TOK_COMMA)) { jt = JOIN_CROSS; on_allowed = false; }
        else if (!natural && (ident_is(ps, "CROSS") || ident_is(ps, "OUTER")) && peek2_ident(ps, "APPLY")) {
            jt = ident_is(ps, "CROSS") ? JOIN_CROSS : JOIN_LEFT;
            consume(ps); consume(ps);
            on_allowed = false;
            apply = true;
        }
        else if (match(ps, TOK_JOIN))   jt = JOIN_INNER;
        else if (ident_is(ps, "INNER")) { consume(ps); expect(ps, TOK_JOIN); jt = JOIN_INNER; }
        else if (!natural && ident_is(ps, "CROSS")) { consume(ps); expect(ps, TOK_JOIN); jt = JOIN_CROSS; on_allowed = false; }
        else if (match(ps, TOK_LEFT))   { if (ident_is(ps, "OUTER")) consume(ps); expect(ps, TOK_JOIN); jt = JOIN_LEFT; }
        else if (match(ps, TOK_RIGHT))  { if (ident_is(ps, "OUTER")) consume(ps); expect(ps, TOK_JOIN); jt = JOIN_RIGHT; }
        else if (ident_is(ps, "FULL"))  { consume(ps); if (ident_is(ps, "OUTER")) consume(ps); expect(ps, TOK_JOIN); jt = JOIN_FULL; }
        else { if (natural) parse_fail(ps, "Expected JOIN after NATURAL", peek(ps)); break; }

        if (n->select_stmt.num_joins >= SV_MAX_JOINS) {
            char m[60];
            snprintf(m, sizeof(m), "Too many JOINs (max %d)", SV_MAX_JOINS);
            parse_fail(ps, m, peek(ps));
            break;
        }
        if (n->select_stmt.num_joins == n->select_stmt.cap_joins) {
            int nc = n->select_stmt.cap_joins ? n->select_stmt.cap_joins * 2 : 4;
            ASTJoin* g = sv_realloc(n->select_stmt.joins, sizeof(ASTJoin) * (size_t)nc);
            if (!g) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            n->select_stmt.joins = g;
            n->select_stmt.cap_joins = nc;
        }
        ASTJoin* j = &n->select_stmt.joins[n->select_stmt.num_joins++];
        memset(j, 0, sizeof(ASTJoin));
        j->type = jt;
        if (ident_is(ps, "LATERAL") || apply) {             // LATERAL (subquery): vede le tabelle a sinistra
            if (ident_is(ps, "LATERAL")) consume(ps);
            j->lateral = true;
            if (jt == JOIN_RIGHT || jt == JOIN_FULL) { parse_fail(ps, "LATERAL works with JOIN, LEFT JOIN and CROSS JOIN", peek(ps)); break; }
        }
        if (tf_here(ps)) {                                  // JOIN JSON_TABLE(t.doc, ...) / GENERATE_SERIES(...): laterale
            j->tf = parse_table_func(ps, j->table_name, sizeof(j->table_name));
            memcpy(j->alias, j->table_name, sizeof(j->alias));
            j->lateral = true;
            if (!ps->result->success) break;
        } else if (peek(ps).type == TOK_LPAREN && (query_starts(ps, 1) || next_is(ps, 1, TOK_VALUES))) {
            j->sub = parse_derived(ps, j->table_name, sizeof(j->table_name));
            memcpy(j->alias, j->table_name, sizeof(j->alias));
            if (!ps->result->success) break;
        } else if (j->lateral) {
            parse_fail(ps, "Expected a subquery or a table function after LATERAL", peek(ps));
            break;
        } else {
            Token tt = table_tok(ps);
            if (tt.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after JOIN", tt); break; }
            copy_text(ps, j->table_name, sizeof(j->table_name), tt.text);
            sv_strlcpy(j->table_db, sizeof(j->table_db), ps->tok_db);
            parse_table_alias(ps, j->alias, sizeof(j->alias));
        }
        j->natural = natural;
        if (natural) { /* le colonne comuni si trovano dopo, conoscendo le tabelle */ }
        else if (on_allowed && match(ps, TOK_ON)) j->condition = parse_expr(ps);
        else if (on_allowed && ident_is(ps, "USING")) {
            consume(ps);
            if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after USING", peek(ps)); break; }
            do {
                Token c = consume(ps);
                if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in USING", c); break; }
                if (j->nusing >= SV_MAX_COLUMNS) {
                    char m[60]; snprintf(m, sizeof(m), "Too many columns in USING (max %d)", SV_MAX_COLUMNS);
                    parse_fail(ps, m, c); break;
                }
                if (!names_push(ps, &j->using_cols, &j->nusing, &j->cap_using, c.text)) { parse_fail(ps, "Out of memory", c); break; }
            } while (match(ps, TOK_COMMA));
            if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the USING columns", peek(ps));
        }
        else if ((jt == JOIN_LEFT || jt == JOIN_RIGHT || jt == JOIN_FULL) && !j->lateral) parse_fail(ps, "LEFT, RIGHT and FULL JOIN need ON, USING or NATURAL", peek(ps));
    }
}

// OVER nome -> copia della finestra definita con WINDOW nome AS (...); false = memoria esaurita
// (prima un clone fallito lasciava NULL nella lista)
static bool win_resolve(ASTExpr* e, const char* name, const WindowSpec* def) {
    if (!e) return true;
    if (e->type == EXPR_WINDOW && e->win && e->win->ref[0] && !strcasecmp(e->win->ref, name)) {
        WindowSpec* w = e->win;
        w->ref[0] = '\0';
        for (int i = 0; i < def->npart; i++) if (!win_add(w, false, ast_expr_clone(def->part[i]), false)) return false;
        for (int i = 0; i < def->nord; i++) if (!win_add(w, true, ast_expr_clone(def->ord[i]), def->desc[i])) return false;
        w->frame = def->frame; w->fs = def->fs; w->fe = def->fe; w->fs_off = def->fs_off; w->fe_off = def->fe_off;
    }
    if (!win_resolve(e->left, name, def) || !win_resolve(e->right, name, def)) return false;
    for (int i = 0; i < e->nargs; i++) if (!win_resolve(e->args[i], name, def)) return false;
    return true;
}

// una finestra OVER nome senza WINDOW nome AS (...)
static bool win_unresolved(const ASTExpr* e) {
    if (!e) return false;
    if (e->type == EXPR_WINDOW && e->win && e->win->ref[0]) return true;
    if (win_unresolved(e->left) || win_unresolved(e->right)) return true;
    for (int i = 0; i < e->nargs; i++) if (win_unresolved(e->args[i])) return true;
    return false;
}

// SELECT ... INTO v1, @v2 (dopo l'elenco o in fondo alla query); INTO OUTFILE / DUMPFILE non ci sono
static void parse_select_into(ParserState* ps, ASTNode* n) {
    if (!ps->result->success || peek(ps).type != TOK_INTO) return;
    consume(ps);
    if (ident_is(ps, "OUTFILE") || ident_is(ps, "DUMPFILE")) { parse_fail(ps, "SELECT ... INTO OUTFILE is not supported: use Export", peek(ps)); return; }
    do {
        if (n->select_stmt.num_into >= SV_MAX_COLUMNS) {
            char m[60]; snprintf(m, sizeof(m), "Too many INTO variables (max %d)", SV_MAX_COLUMNS);
            parse_fail(ps, m, peek(ps)); return;
        }
        char v[64];
        Token at = peek(ps);
        if (!parse_target(ps, v, sizeof(v))) return;
        if (!names_push(ps, &n->select_stmt.into, &n->select_stmt.num_into, &n->select_stmt.cap_into, "")) { parse_fail(ps, "Out of memory", at); return; }
        sv_strlcpy(n->select_stmt.into[n->select_stmt.num_into - 1], 64, v);
    } while (match(ps, TOK_COMMA));
}

// ── ROLLUP / CUBE / GROUPING SETS: un ramo (UNION ALL) per insieme di raggruppamento ──

static bool expr_same(const ASTExpr* a, const ASTExpr* b) {
    char x[512], y[512];
    ast_expr_format(a, x, sizeof(x));
    ast_expr_format(b, y, sizeof(y));
    return !strcasecmp(x, y);
}

// in e: le espressioni tolte dal raggruppamento diventano NULL, GROUPING(x) diventa 1 (tolta) o 0
static ASTExpr* gs_rewrite(ASTExpr* e, ASTExpr** removed, int nr, ASTExpr** kept, int nk) {
    if (!e) return NULL;
    if (e->type == EXPR_FUNC && !strcmp(e->func, "GROUPING")) {
        int64_t v = 0;
        for (int a = 0; a < e->nargs; a++) {
            bool rm = false;
            for (int i = 0; i < nr && !rm; i++) rm = expr_same(e->args[a], removed[i]);
            v = (v << 1) | (rm ? 1 : 0);
        }
        ASTExpr* lit = new_expr(EXPR_INT);
        if (!lit) return e;
        lit->int_val = v;
        if (e->alias[0]) sv_strlcpy(lit->alias, sizeof(lit->alias), e->alias);
        else ast_expr_format(e, lit->alias, sizeof(lit->alias));
        ast_expr_free(e);
        return lit;
    }
    if (e->type != EXPR_AGG && e->type != EXPR_WINDOW) {
        bool keep = false;
        for (int i = 0; i < nk && !keep; i++) keep = expr_same(e, kept[i]);
        if (!keep)
            for (int i = 0; i < nr; i++)
                if (expr_same(e, removed[i])) {
                    ASTExpr* nl = new_expr(EXPR_NULL);
                    if (!nl) return e;
                    if (e->alias[0]) sv_strlcpy(nl->alias, sizeof(nl->alias), e->alias);
                    else if (e->type == EXPR_COLUMN) sv_strlcpy(nl->alias, sizeof(nl->alias), e->col_name);
                    ast_expr_free(e);
                    return nl;
                }
    }
    if (e->type == EXPR_AGG) return e;                       // dentro un aggregato i valori restano quelli delle righe
    e->left = gs_rewrite(e->left, removed, nr, kept, nk);
    e->right = gs_rewrite(e->right, removed, nr, kept, nk);
    for (int i = 0; i < e->nargs; i++) e->args[i] = gs_rewrite(e->args[i], removed, nr, kept, nk);
    return e;
}

// tiene le espressioni di GROUP BY del bit mask (le altre vengono tolte e diventano NULL nell'elenco)
static void gs_apply(ASTNode* n, uint32_t mask) {
    ASTExpr* kept[SV_MAX_GROUP_SETS];               // (parse_group_by: al massimo SV_MAX_GROUP_SETS con gli insiemi)
    ASTExpr* removed[SV_MAX_GROUP_SETS];
    int nk = 0, nr = 0;
    for (int j = 0; j < n->select_stmt.num_group; j++) {
        if (mask >> j & 1u) kept[nk++] = n->select_stmt.group_exprs[j];
        else removed[nr++] = n->select_stmt.group_exprs[j];
    }
    for (int i = 0; i < n->select_stmt.num_cols; i++)
        n->select_stmt.columns[i] = gs_rewrite(n->select_stmt.columns[i], removed, nr, kept, nk);
    n->select_stmt.having = gs_rewrite(n->select_stmt.having, removed, nr, kept, nk);
    for (int i = 0; i < nr; i++) ast_expr_free(removed[i]);
    for (int i = 0; i < nk; i++) n->select_stmt.group_exprs[i] = kept[i];
    n->select_stmt.num_group = nk;
}

// GROUP BY con ROLLUP(...) / CUBE(...) / GROUPING SETS (...) / ... WITH ROLLUP: espressioni distinte in
// group_exprs, insiemi (bit mask) in sets; false se è un GROUP BY normale
// un'espressione in più in GROUP BY; false = errore già segnalato
static bool group_room(ParserState* ps, ASTNode* n) {
    if (n->select_stmt.num_group >= SV_MAX_GROUP) {
        char m[64];
        snprintf(m, sizeof(m), "Too many GROUP BY expressions (max %d)", SV_MAX_GROUP);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    if (n->select_stmt.num_group < n->select_stmt.cap_group) return true;
    int nc = n->select_stmt.cap_group ? n->select_stmt.cap_group * 2 : 4;
    ASTExpr** g = sv_realloc(n->select_stmt.group_exprs, sizeof(ASTExpr*) * (size_t)nc);
    if (!g) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    n->select_stmt.group_exprs = g;
    n->select_stmt.cap_group = nc;
    return true;
}

// GROUP BY 2 = la seconda espressione della SELECT, come MySQL (prima un numero era una costante: un solo gruppo)
static ASTExpr* group_positional(ParserState* ps, ASTNode* n, ASTExpr* ex) {
    if (!ex || ex->type != EXPR_INT) return ex;
    long long k = ex->int_val;
    if (k < 1 || k > n->select_stmt.num_cols) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Unknown column '%lld' in 'group statement'", k);
        parse_fail(ps, msg, peek(ps));
        ast_expr_free(ex);
        return NULL;
    }
    const ASTExpr* col = n->select_stmt.columns[k - 1];
    if (col->type == EXPR_STAR) return ex;                 // SELECT *: lasciato com'è
    ASTExpr* c = ast_expr_clone(col);
    if (!c) return ex;
    c->alias[0] = '\0';
    ast_expr_free(ex);
    return c;
}

static bool parse_group_by(ParserState* ps, ASTNode* n, uint32_t* sets, int* nsets) {
    *nsets = 0;
    bool wide = false;                    // un'espressione oltre la 32ª: niente insiemi a bit (solo GROUP BY normale)
    uint32_t plain = 0;
    uint32_t base_sets[64];
    int nb = 0;
    bool special = false;
    #define G_ADD(ex, idx) do { int _f = -1; ex = group_positional(ps, n, ex); if (!ex) return false; \
        for (int _j = 0; _j < n->select_stmt.num_group; _j++) if (expr_same(n->select_stmt.group_exprs[_j], ex)) { _f = _j; break; } \
        if (_f >= 0) { ast_expr_free(ex); idx = _f; } \
        else if (!group_room(ps, n)) { ast_expr_free(ex); return false; } \
        else { idx = n->select_stmt.num_group; n->select_stmt.group_exprs[n->select_stmt.num_group++] = ex; } \
        if (idx >= SV_MAX_GROUP_SETS) wide = true; } while (0)
    #define G_BIT(ix) ((ix) < SV_MAX_GROUP_SETS ? 1u << (ix) : 0u)
    // prodotto degli insiemi delle parti (come lo standard: GROUP BY a, ROLLUP(b) = (a, b), (a))
    uint32_t acc[64] = { 0 };
    int nacc = 1;
    do {
        uint32_t part[64];
        int np = 0;
        if ((ident_is(ps, "ROLLUP") || ident_is(ps, "CUBE")) && next_is(ps, 1, TOK_LPAREN)) {
            bool cube = ident_is(ps, "CUBE");
            consume(ps); consume(ps);
            int idx[16], ni = 0;
            do {
                ASTExpr* g = parse_expr(ps);
                if (!g || ni >= 16) { ast_expr_free(g); if (ps->result->success) parse_fail(ps, "Too many ROLLUP / CUBE expressions", peek(ps)); return false; }
                G_ADD(g, idx[ni]);
                ni++;
            } while (match(ps, TOK_COMMA));
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); return false; }
            if (cube && ni > 6) { parse_fail(ps, "CUBE supports up to 6 expressions", peek(ps)); return false; }
            if (cube) for (int m = (1 << ni) - 1; m >= 0; m--) { uint32_t s = 0; for (int k = 0; k < ni; k++) if (m >> (ni - 1 - k) & 1) s |= G_BIT(idx[k]); part[np++] = s; }
            else for (int k = ni; k >= 0; k--) { uint32_t s = 0; for (int q = 0; q < k; q++) s |= G_BIT(idx[q]); part[np++] = s; }
            special = true;
        } else if (ident_is(ps, "GROUPING") && peek2_ident(ps, "SETS")) {
            consume(ps); consume(ps);
            if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after GROUPING SETS", peek(ps)); return false; }
            do {
                uint32_t s = 0;
                if (match(ps, TOK_LPAREN)) {
                    if (!match(ps, TOK_RPAREN)) {
                        do { ASTExpr* g = parse_expr(ps); int ix; if (!g) return false; G_ADD(g, ix); s |= G_BIT(ix); } while (match(ps, TOK_COMMA));
                        if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); return false; }
                    }
                } else { ASTExpr* g = parse_expr(ps); int ix; if (!g) return false; G_ADD(g, ix); s |= G_BIT(ix); }
                if (np >= 64) { parse_fail(ps, "Too many grouping sets (max 64)", peek(ps)); return false; }
                part[np++] = s;
            } while (match(ps, TOK_COMMA));
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after GROUPING SETS", peek(ps)); return false; }
            special = true;
        } else {
            ASTExpr* g = parse_expr(ps);
            if (!g) return false;
            int ix;
            G_ADD(g, ix);
            plain |= G_BIT(ix);
            part[np++] = G_BIT(ix);
        }
        uint32_t nx[64];
        int nn = 0;
        for (int a = 0; a < nacc; a++)
            for (int b = 0; b < np; b++) {
                if (nn >= 64) { parse_fail(ps, "Too many grouping sets (max 64)", peek(ps)); return false; }
                nx[nn++] = acc[a] | part[b];
            }
        memcpy(acc, nx, sizeof(uint32_t) * (size_t)nn);
        nacc = nn;
    } while (ps->result->success && match(ps, TOK_COMMA));
    #undef G_ADD
    #undef G_BIT
    if (ident_is(ps, "WITH") && peek2_ident(ps, "ROLLUP")) {   // GROUP BY a, b WITH ROLLUP (MySQL)
        consume(ps); consume(ps);
        if (special) { parse_fail(ps, "WITH ROLLUP cannot be combined with ROLLUP / CUBE / GROUPING SETS", peek(ps)); return false; }
        int ng = n->select_stmt.num_group;
        if (ng > SV_MAX_GROUP_SETS) { wide = true; special = true; goto too_wide; }   // (acc ha 64 posti)
        nacc = 0;
        for (int k = ng; k >= 0; k--) acc[nacc++] = k == 32 ? 0xFFFFFFFFu : ((1u << k) - 1u);
        special = true;
    }
too_wide:
    (void)plain; (void)base_sets; (void)nb;
    if (!special) return false;
    if (wide) {
        char m[100];
        snprintf(m, sizeof(m), "ROLLUP / CUBE / GROUPING SETS support up to %d GROUP BY expressions", SV_MAX_GROUP_SETS);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    memcpy(sets, acc, sizeof(uint32_t) * (size_t)nacc);
    *nsets = nacc;
    return true;
}

static ASTNode* parse_select_core(ParserState* ps) {
    int core_start = ps->pos;
    ASTNode* n = sv_calloc(1, sizeof(ASTNode));
    if (!n) return NULL;
    n->type = NODE_SELECT;
    if (!match(ps, TOK_SELECT)) { parse_fail(ps, "Expected SELECT", peek(ps)); return n; }

    for (;;) {                                         // DISTINCT / ALL e i modificatori di MySQL
        if (match(ps, TOK_DISTINCT)) { n->select_stmt.distinct = true; continue; }
        if (match(ps, TOK_ALL)) continue;
        if (ident_is(ps, "DISTINCTROW")) { consume(ps); n->select_stmt.distinct = true; continue; }
        if (ident_is(ps, "SQL_CALC_FOUND_ROWS")) { consume(ps); n->select_stmt.calc_found = true; continue; }
        if (ident_is(ps, "SQL_NO_CACHE") || ident_is(ps, "SQL_CACHE") || ident_is(ps, "HIGH_PRIORITY") || ident_is(ps, "STRAIGHT_JOIN") ||
            ident_is(ps, "SQL_SMALL_RESULT") || ident_is(ps, "SQL_BIG_RESULT") || ident_is(ps, "SQL_BUFFER_RESULT")) { consume(ps); continue; }
        break;
    }

    // elenco: *  |  tabella.*  |  espressione [[AS] alias]
    n->select_stmt.num_cols = 0;
    do {
        ASTExpr* e = NULL;
        if (peek(ps).type == TOK_STAR) {
            consume(ps);
            e = new_expr(EXPR_STAR);
        } else if (peek(ps).type == TOK_IDENTIFIER && next_is(ps, 1, TOK_DOT) && next_is(ps, 2, TOK_STAR)) {
            Token t = consume(ps);
            consume(ps); consume(ps);
            e = new_expr(EXPR_STAR);
            if (e) copy_text(ps, e->table_name, sizeof(e->table_name), t.text);
        } else {
            e = parse_expr(ps);
            if (e && (match(ps, TOK_AS) || (peek(ps).type == TOK_IDENTIFIER && !alias_forbidden(ps)))) {
                Token al = consume(ps);
                if (al.type != TOK_IDENTIFIER && al.type != TOK_STRING) parse_fail(ps, "Expected an alias after AS", al);
                copy_text(ps, e->alias, sizeof(e->alias), al.text);
            }
        }
        if (!e) { if (ps->result->success) parse_fail(ps, "Out of memory", peek(ps)); break; }
        if (!ast_select_push(n, e)) { ast_expr_free(e); parse_fail(ps, "Too many columns in SELECT (max 1024)", peek(ps)); break; }
    } while (ps->result->success && match(ps, TOK_COMMA));
    parse_select_into(ps, n);

    if (!ps->result->success) return n;
    // senza FROM (SELECT 1, SELECT NOW()): nessuna tabella
    if (!match(ps, TOK_FROM)) {
        Token nx = peek(ps);
        if (nx.type != TOK_EOF && nx.type != TOK_SEMICOLON && nx.type != TOK_WHERE && nx.type != TOK_ORDER &&
            nx.type != TOK_LIMIT && nx.type != TOK_RPAREN && nx.type != TOK_UNION && nx.type != TOK_GROUP &&
            nx.type != TOK_HAVING && !ident_is(ps, "INTERSECT") && !ident_is(ps, "EXCEPT") && !ident_is(ps, "MINUS"))
            parse_fail(ps, "Expected FROM", nx);
    } else if (ident_is(ps, "DUAL") && !next_is(ps, 1, TOK_DOT)) {
        consume(ps);                                        // FROM DUAL (MySQL / Oracle): nessuna tabella
    } else {
        parse_from_clause(ps, n);
    }

    if (ps->result->success && match(ps, TOK_WHERE)) n->select_stmt.where = parse_expr(ps);

    uint32_t gsets[64];
    int ngsets = 0;
    if (ps->result->success && match(ps, TOK_GROUP)) {
        expect(ps, TOK_BY);
        if (!parse_group_by(ps, n, gsets, &ngsets)) ngsets = 0;
    }

    if (ps->result->success && match(ps, TOK_HAVING)) n->select_stmt.having = parse_expr(ps);
    // WINDOW w AS (spec) [, ...]: le funzioni con OVER w prendono quella finestra
    if (ps->result->success && ident_is(ps, "WINDOW") && next_is(ps, 1, TOK_IDENTIFIER)) {
        consume(ps);
        do {
            Token nm = consume(ps);
            if (nm.type != TOK_IDENTIFIER || !match(ps, TOK_AS) || !match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected name AS (window) after WINDOW", nm); break; }
            WindowSpec def;
            memset(&def, 0, sizeof(def));
            parse_window_spec(ps, &def);
            if (ps->result->success) {
                for (int i = 0; i < n->select_stmt.num_cols; i++)
                    if (!win_resolve(n->select_stmt.columns[i], nm.text, &def)) { parse_fail(ps, "Out of memory", nm); break; }
            }
            win_clear(&def);
        } while (ps->result->success && match(ps, TOK_COMMA));
    }
    // ROLLUP / CUBE / GROUPING SETS: questo nodo è il primo insieme, gli altri sono riletture della stessa SELECT
    if (ps->result->success && ngsets > 0 && !ps->gs_nested) {
        int end = ps->pos;
        ASTNode* tail = n;
        for (int k = 1; k < ngsets && ps->result->success; k++) {
            ps->pos = core_start;
            ps->gs_nested++;
            ASTNode* arm = parse_select_core(ps);
            ps->gs_nested--;
            if (!arm || !ps->result->success) { free_node(arm); break; }
            gs_apply(arm, gsets[k]);
            tail->select_stmt.set_op = SETOP_UNION;
            tail->select_stmt.set_all = true;
            tail->select_stmt.set_next = arm;
            tail = arm;
        }
        ps->pos = end;
        gs_apply(n, gsets[0]);
    } else if (ps->result->success && ngsets > 0) {
        // rilettura: solo le espressioni (il chiamante applica il suo insieme)
    }

    return n;
}

// [ORDER BY ...] [LIMIT n [OFFSET m] | LIMIT m, n]
// numero di righe di LIMIT / OFFSET / FETCH (CR-A4): prima atoi, che oltre INT_MAX troncava a 32 bit
// (LIMIT 7, 18446744073709551615, l'idioma di MySQL per "fino alla fine", dava 0 righe). Oltre INT32_MAX il valore
// si satura: per LIMIT vuol dire "senza limite", per OFFSET "oltre l'ultima riga" (nessuna tabella ne ha 2^31)
static int row_count(const char* s) {
    errno = 0;
    char* end;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || s[0] == '-') return 0;
    if (errno == ERANGE || v > (unsigned long long)INT32_MAX) return INT32_MAX;
    return (int)v;
}

static void parse_order_limit(ParserState* ps, ASTNode* n) {
    if (ps->result->success && match(ps, TOK_ORDER)) {
        expect(ps, TOK_BY);
        do {
            if (n->select_stmt.num_order >= SV_MAX_ORDER) {
                char m[64];
                snprintf(m, sizeof(m), "Too many ORDER BY expressions (max %d)", SV_MAX_ORDER);
                parse_fail(ps, m, peek(ps));
                break;
            }
            if (n->select_stmt.num_order == n->select_stmt.cap_order) {
                int nc = n->select_stmt.cap_order ? n->select_stmt.cap_order * 2 : 4;
                ASTExpr** oe = sv_realloc(n->select_stmt.order_exprs, sizeof(ASTExpr*) * (size_t)nc);
                if (oe) n->select_stmt.order_exprs = oe;
                bool* od = oe ? sv_realloc(n->select_stmt.order_desc, sizeof(bool) * (size_t)nc) : NULL;
                if (od) n->select_stmt.order_desc = od;
                char* on = od ? sv_realloc(n->select_stmt.order_nulls, (size_t)nc) : NULL;
                if (!on) { parse_fail(ps, "Out of memory", peek(ps)); break; }
                n->select_stmt.order_nulls = on;
                n->select_stmt.cap_order = nc;
            }
            ASTExpr* o = parse_expr(ps);
            if (!o) break;
            int k = n->select_stmt.num_order++;
            n->select_stmt.order_exprs[k] = o;
            n->select_stmt.order_desc[k] = false;
            n->select_stmt.order_nulls[k] = 0;
            if (match(ps, TOK_DESC)) n->select_stmt.order_desc[k] = true;
            else match(ps, TOK_ASC);
            if (ident_is(ps, "NULLS") && (peek2_ident(ps, "FIRST") || peek2_ident(ps, "LAST"))) {   // NULLS FIRST | LAST
                consume(ps);
                n->select_stmt.order_nulls[k] = (char)toupper((unsigned char)consume(ps).text[0]);
            }
        } while (ps->result->success && match(ps, TOK_COMMA));
    }
    // standard: OFFSET n {ROW | ROWS} [FETCH {FIRST | NEXT} [n] {ROW | ROWS} ONLY]
    if (ps->result->success && ident_is(ps, "OFFSET") && next_is(ps, 1, TOK_INTEGER)) {
        consume(ps);
        n->select_stmt.offset = row_count(consume(ps).text);
        if (peek(ps).type == TOK_ROW || ident_is(ps, "ROWS")) consume(ps);
        if (!ident_is(ps, "FETCH")) { n->select_stmt.has_limit = true; n->select_stmt.limit = INT32_MAX; }
    }
    if (ps->result->success && ident_is(ps, "FETCH") && (peek2_ident(ps, "FIRST") || peek2_ident(ps, "NEXT"))) {
        consume(ps); consume(ps);
        int lim = 1;
        if (peek(ps).type == TOK_INTEGER) lim = row_count(consume(ps).text);
        if (peek(ps).type == TOK_ROW || ident_is(ps, "ROWS")) consume(ps);
        if (!ident_is(ps, "ONLY")) { parse_fail(ps, "Expected ONLY after FETCH FIRST n ROWS (WITH TIES is not supported)", peek(ps)); return; }
        consume(ps);
        n->select_stmt.limit = lim;
        n->select_stmt.has_limit = true;
    }

    if (ps->result->success && match(ps, TOK_LIMIT)) {
        Token a = consume(ps);
        if (a.type != TOK_INTEGER || a.text[0] == '-') parse_fail(ps, "LIMIT expects a number >= 0", a);
        n->select_stmt.limit = row_count(a.text);
        n->select_stmt.has_limit = true;
        if (match(ps, TOK_COMMA)) {
            Token b = consume(ps);
            if (b.type != TOK_INTEGER || b.text[0] == '-') parse_fail(ps, "LIMIT expects a number >= 0", b);
            n->select_stmt.offset = n->select_stmt.limit;
            n->select_stmt.limit = row_count(b.text);
        } else if (ident_is(ps, "OFFSET")) {
            consume(ps);
            Token b = consume(ps);
            if (b.type != TOK_INTEGER || b.text[0] == '-') parse_fail(ps, "OFFSET expects a number >= 0", b);
            n->select_stmt.offset = row_count(b.text);
        }
    }
    // FOR UPDATE / FOR SHARE [NOWAIT | SKIP LOCKED] / LOCK IN SHARE MODE: i lock li prende già la transazione
    if (ps->result->success && word_is(ps, "FOR") && (peek2_ident(ps, "UPDATE") || peek2_ident(ps, "SHARE") || next_is(ps, 1, TOK_UPDATE))) {
        consume(ps); consume(ps);
        if (ident_is(ps, "NOWAIT")) consume(ps);
        else if (ident_is(ps, "SKIP")) { consume(ps); if (ident_is(ps, "LOCKED")) consume(ps); }
    } else if (ps->result->success && ident_is(ps, "LOCK") && next_is(ps, 1, TOK_IN)) {
        consume(ps); consume(ps);
        if (ident_is(ps, "SHARE")) consume(ps);
        if (ident_is(ps, "MODE")) consume(ps);
    }
}

// query := [WITH nome AS (query) {, ...}] core { (UNION [ALL] | INTERSECT | EXCEPT) core }
//          [ORDER BY ...] [LIMIT ...]
static ASTNode* parse_query(ParserState* ps) {
    ASTCte* ctes = NULL;
    int nctes = 0;
    if (ident_is(ps, "WITH")) {
        consume(ps);
        bool recursive = false;
        if (ident_is(ps, "RECURSIVE")) { consume(ps); recursive = true; }
        do {
            Token nm = consume(ps);
            if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a name after WITH", nm); break; }
            ASTCte* nc = sv_realloc(ctes, sizeof(ASTCte) * (size_t)(nctes + 1));
            if (!nc) { parse_fail(ps, "Out of memory", nm); break; }
            ctes = nc;
            ASTCte* c = &ctes[nctes++];
            memset(c, 0, sizeof(*c));
            copy_text(ps, c->name, sizeof(c->name), nm.text);
            c->recursive = recursive;
            if (match(ps, TOK_LPAREN)) {                               // WITH nome (colonne) AS ...
                do {
                    Token col = consume(ps);
                    if (col.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", col); break; }
                    if (c->ncols >= SV_MAX_COLUMNS) {
                        char m[60]; snprintf(m, sizeof(m), "Too many columns (max %d)", SV_MAX_COLUMNS);
                        parse_fail(ps, m, col); break;
                    }
                    if (!names_push(ps, &c->cols, &c->ncols, &c->cap_cols, col.text)) { parse_fail(ps, "Out of memory", col); break; }
                } while (match(ps, TOK_COMMA));
                if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the column names", peek(ps));
                if (!ps->result->success) break;
            }
            if (!match(ps, TOK_AS)) { parse_fail(ps, "Expected AS after the WITH name", peek(ps)); break; }
            if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after AS", peek(ps)); break; }
            c->node = parse_query(ps);
            if (!ps->result->success) break;
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the WITH query", peek(ps)); break; }
        } while (match(ps, TOK_COMMA));
        if (!ps->result->success) {
            for (int i = 0; i < nctes; i++) { free_node(ctes[i].node); free(ctes[i].cols); }
            free(ctes);
            return NULL;
        }
    }

    ASTNode* head = parse_select_core(ps);
    if (!head) { for (int i = 0; i < nctes; i++) { free_node(ctes[i].node); free(ctes[i].cols); } free(ctes); return NULL; }
    head->select_stmt.ctes = ctes;
    head->select_stmt.num_ctes = nctes;
    ASTNode* tail = head;
    while (ps->result->success) {
        int op;
        if (match(ps, TOK_UNION)) op = SETOP_UNION;
        else if (ident_is(ps, "INTERSECT")) { consume(ps); op = SETOP_INTERSECT; }
        else if (ident_is(ps, "EXCEPT") || ident_is(ps, "MINUS")) { consume(ps); op = SETOP_EXCEPT; }
        else break;
        bool all = match(ps, TOK_ALL);
        if (!all) match(ps, TOK_DISTINCT);
        if (all && op != SETOP_UNION) { parse_fail(ps, "Only UNION supports ALL", peek(ps)); break; }
        tail->select_stmt.set_op = op;
        tail->select_stmt.set_all = all;
        if (peek(ps).type == TOK_LPAREN) { parse_fail(ps, "Write the SELECT of a UNION / INTERSECT / EXCEPT without parentheses", peek(ps)); break; }
        ASTNode* arm = parse_select_core(ps);
        tail->select_stmt.set_next = arm;
        if (!arm) break;
        tail = arm;
    }
    parse_order_limit(ps, head);
    if (ps->result->success && peek(ps).type == TOK_INTO && head->select_stmt.num_into == 0) parse_select_into(ps, head);
    for (ASTNode* arm = head; arm && ps->result->success; arm = arm->select_stmt.set_next)
        for (int i = 0; i < arm->select_stmt.num_cols; i++)
            if (win_unresolved(arm->select_stmt.columns[i])) { parse_fail(ps, "Unknown window name after OVER (define it with WINDOW name AS (...))", peek(ps)); break; }
    return head;
}

static ASTNode* parse_select(ParserState* ps) { return parse_query(ps); }

// INSERT INTO t [(colonne)] VALUES (espr, ...) [, (espr, ...)] ...
static bool peek2_ident(ParserState* ps, const char* w);

// [ON DUPLICATE KEY UPDATE col = espr {, col = espr}]

// spazio per un'altra colonna in UPDATE ... SET (tutte le liste insieme); false = errore già segnalato
static bool upd_set_room(ParserState* ps, ASTNode* n) {
    int k = n->update_stmt.num_sets;
    if (k >= SV_MAX_SETS) {
        char m[80];
        snprintf(m, sizeof(m), "Too many columns in SET (max %d)", SV_MAX_SETS);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    if (k < n->update_stmt.cap_sets) return true;
    int nc = n->update_stmt.cap_sets ? n->update_stmt.cap_sets * 2 : 8;
    char (*c)[64] = sv_realloc(n->update_stmt.set_cols, sizeof(*c) * (size_t)nc);
    if (c) n->update_stmt.set_cols = c;
    ASTExpr** e = c ? sv_realloc(n->update_stmt.set_exprs, sizeof(ASTExpr*) * (size_t)nc) : NULL;
    if (e) n->update_stmt.set_exprs = e;
    char (*t)[64] = e ? sv_realloc(n->update_stmt.set_tables, sizeof(*t) * (size_t)nc) : NULL;
    if (t) n->update_stmt.set_tables = t;
    char** x = t ? sv_realloc(n->update_stmt.set_texts, sizeof(char*) * (size_t)nc) : NULL;
    if (!x) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    n->update_stmt.set_texts = x;
    for (int i = n->update_stmt.cap_sets; i < nc; i++) x[i] = NULL;
    n->update_stmt.cap_sets = nc;
    return true;
}

// spazio per un'altra colonna in ON DUPLICATE KEY UPDATE / ON CONFLICT DO UPDATE
static bool ins_dup_room(ParserState* ps, ASTNode* n, const char* what) {
    int k = n->insert_stmt.num_dup;
    if (k >= SV_MAX_SETS) {
        char m[100];
        snprintf(m, sizeof(m), "Too many columns in %s (max %d)", what, SV_MAX_SETS);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    if (k < n->insert_stmt.cap_dup) return true;
    int nc = n->insert_stmt.cap_dup ? n->insert_stmt.cap_dup * 2 : 8;
    char (*c)[64] = sv_realloc(n->insert_stmt.dup_cols, sizeof(*c) * (size_t)nc);
    if (c) n->insert_stmt.dup_cols = c;
    ASTExpr** e = c ? sv_realloc(n->insert_stmt.dup_exprs, sizeof(ASTExpr*) * (size_t)nc) : NULL;
    if (!e) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    n->insert_stmt.dup_exprs = e;
    n->insert_stmt.cap_dup = nc;
    return true;
}

static void parse_on_duplicate(ParserState* ps, ASTNode* n) {
    // PostgreSQL / SQLite: ON CONFLICT [(colonne) | ON CONSTRAINT nome] DO NOTHING | DO UPDATE SET c = espr [, ...] [WHERE cond]
    // (EXCLUDED.c è il valore proposto): come INSERT IGNORE / ON DUPLICATE KEY UPDATE
    if (ps->result->success && peek(ps).type == TOK_ON && peek2_ident(ps, "CONFLICT")) {
        consume(ps); consume(ps);
        if (match(ps, TOK_LPAREN)) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); match(ps, TOK_RPAREN); }
        else if (peek(ps).type == TOK_ON && peek2_ident(ps, "CONSTRAINT")) { consume(ps); consume(ps); consume(ps); }
        if (!ident_is(ps, "DO")) { parse_fail(ps, "Expected DO NOTHING or DO UPDATE after ON CONFLICT", peek(ps)); return; }
        consume(ps);
        if (ident_is(ps, "NOTHING")) { consume(ps); n->insert_stmt.mode = INS_IGNORE; return; }
        if (!match(ps, TOK_UPDATE) || !match(ps, TOK_SET)) { parse_fail(ps, "Expected DO UPDATE SET", peek(ps)); return; }
        snprintf(n->insert_stmt.row_alias, sizeof(n->insert_stmt.row_alias), "EXCLUDED");
        do {
            if (!ins_dup_room(ps, n, "ON CONFLICT DO UPDATE")) return;
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; }
            if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '='", peek(ps)); return; }
            ASTExpr* v = parse_expr(ps);
            if (!v) return;
            int k = n->insert_stmt.num_dup++;
            copy_text(ps, n->insert_stmt.dup_cols[k], sizeof(n->insert_stmt.dup_cols[k]), c.text);
            n->insert_stmt.dup_exprs[k] = v;
        } while (match(ps, TOK_COMMA));
        if (match(ps, TOK_WHERE)) {                       // aggiorna solo se cond: c = CASE WHEN cond THEN nuovo ELSE c END
            ASTExpr* cond = parse_expr(ps);
            if (!cond) return;
            for (int k = 0; k < n->insert_stmt.num_dup; k++) {
                ASTExpr* cs = new_expr(EXPR_CASE);
                ASTExpr** a = cs ? sv_calloc(2, sizeof(ASTExpr*)) : NULL;
                ASTExpr* keep = new_expr(EXPR_COLUMN);
                if (!a || !keep) { free(cs); free(a); free(keep); ast_expr_free(cond); parse_fail(ps, "Out of memory", peek(ps)); return; }
                sv_strlcpy(keep->col_name, sizeof(keep->col_name), n->insert_stmt.dup_cols[k]);
                a[0] = k == n->insert_stmt.num_dup - 1 ? cond : ast_expr_clone(cond);
                a[1] = n->insert_stmt.dup_exprs[k];
                cs->args = a; cs->nargs = 2; cs->right = keep;
                cs->depth = (a[0]->depth > a[1]->depth ? a[0]->depth : a[1]->depth) + 1;
                n->insert_stmt.dup_exprs[k] = cs;
            }
        }
        return;
    }
    if (!ps->result->success || peek(ps).type != TOK_ON || !peek2_ident(ps, "DUPLICATE")) return;
    consume(ps);
    consume(ps);
    if (!match(ps, TOK_KEY) || !match(ps, TOK_UPDATE)) { parse_fail(ps, "Expected ON DUPLICATE KEY UPDATE", peek(ps)); return; }
    do {
        if (!ins_dup_room(ps, n, "ON DUPLICATE KEY UPDATE")) return;
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; }
        if (match(ps, TOK_DOT)) { c = consume(ps); if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; } }
        if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '='", peek(ps)); return; }
        ASTExpr* v = parse_expr(ps);
        if (!v) return;
        int k = n->insert_stmt.num_dup++;
        copy_text(ps, n->insert_stmt.dup_cols[k], sizeof(n->insert_stmt.dup_cols[k]), c.text);
        n->insert_stmt.dup_exprs[k] = v;
    } while (match(ps, TOK_COMMA));
}

static void parse_insert(ParserState* ps, ASTNode* n) {
    n->type = NODE_INSERT;
    // MySQL: INSERT [LOW_PRIORITY | DELAYED | HIGH_PRIORITY] [IGNORE] [INTO] t
    while (ident_is(ps, "LOW_PRIORITY") || ident_is(ps, "DELAYED") || ident_is(ps, "HIGH_PRIORITY")) consume(ps);
    if (ident_is(ps, "IGNORE")) { consume(ps); n->insert_stmt.mode = INS_IGNORE; }
    match(ps, TOK_INTO);
    Token tn = table_tok(ps);
    if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after INSERT INTO", tn); return; }
    copy_text(ps, n->insert_stmt.table_name, sizeof(n->insert_stmt.table_name), tn.text);
    if (match(ps, TOK_LPAREN) && !match(ps, TOK_RPAREN)) {      // MySQL: "()" = nessuna colonna (tutti i default)
        do {
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; }
            char* cname = sv_strdup(c.text);
            if (!ast_insert_push_col(n, cname)) { free(cname); parse_fail(ps, "Too many columns in INSERT (max 1024)", c); return; }
        } while (match(ps, TOK_COMMA));
        if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the column list", peek(ps)); return; }
    }
    if (ident_is(ps, "DEFAULT") && n->insert_stmt.num_cols == 0) {   // PostgreSQL / SQLite: DEFAULT VALUES
        consume(ps);
        if (!match(ps, TOK_VALUES)) { parse_fail(ps, "Expected VALUES after DEFAULT", peek(ps)); return; }
        n->insert_stmt.num_rows = 1;
        n->insert_stmt.num_values = 0;
        return;
    }
    if (query_starts(ps, 0)) {                                    // INSERT INTO t SELECT ...
        n->insert_stmt.select = parse_query(ps);
        parse_on_duplicate(ps, n);
        return;
    }
    if (match(ps, TOK_SET) && n->insert_stmt.num_cols == 0) {    // MySQL: INSERT INTO t SET a = 1, b = 2
        int cap = 0;
        do {
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in SET", c); return; }
            if (n->insert_stmt.num_cols >= SV_MAX_COLUMNS) { parse_fail(ps, "Too many columns in INSERT (max 1024)", c); return; }
            if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '=' in SET", peek(ps)); return; }
            ASTExpr* v = parse_expr(ps);
            if (!v) return;
            if (n->insert_stmt.num_cols >= cap) {
                cap = cap ? cap * 2 : 16;
                ASTExpr** nv = sv_realloc(n->insert_stmt.values, sizeof(ASTExpr*) * (size_t)cap);
                if (!nv) { ast_expr_free(v); parse_fail(ps, "Out of memory", peek(ps)); return; }
                n->insert_stmt.values = nv;
            }
            int at = n->insert_stmt.num_cols;
            char* cname = sv_strdup(c.text);
            if (!ast_insert_push_col(n, cname)) { free(cname); ast_expr_free(v); parse_fail(ps, "Out of memory", peek(ps)); return; }
            n->insert_stmt.values[at] = v;
            n->insert_stmt.num_values = n->insert_stmt.num_cols;
            n->insert_stmt.num_rows = 1;
        } while (match(ps, TOK_COMMA));
        parse_on_duplicate(ps, n);
        return;
    }
    if (!match(ps, TOK_VALUES) && !(ident_is(ps, "VALUE") && (consume(ps), true))) { parse_fail(ps, "Expected VALUES or SELECT", peek(ps)); return; }
    // i valori sono in un unico array, riga dopo riga; nell'AST restano solo righe complete
    int cap = 0, total = 0;
    do {
        if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' before the values", peek(ps)); return; }
        int count = 0;
        bool ok = true;
        if (peek(ps).type != TOK_RPAREN) do {                     // "()" = una riga di soli default
            if (count >= SV_MAX_COLUMNS) { parse_fail(ps, "Too many values in INSERT (max 1024 per row)", peek(ps)); ok = false; break; }
            if (total + count >= cap) {
                int nc = cap ? cap * 2 : 64;
                ASTExpr** nv = sv_realloc(n->insert_stmt.values, sizeof(ASTExpr*) * (size_t)nc);
                if (!nv) { parse_fail(ps, "Out of memory", peek(ps)); ok = false; break; }
                n->insert_stmt.values = nv;
                cap = nc;
            }
            // un letterale da solo (il caso dei dump: migliaia di valori per INSERT): direttamente, senza scendere per
            // la decina di livelli di precedenza delle espressioni (stesso nodo di parse_primary)
            TokenType t0 = peek(ps).type, t1 = ps->pos + 1 < ps->tokens->count ? ps->tokens->tokens[ps->pos + 1].type : TOK_EOF;
            bool lit = (t0 == TOK_INTEGER || t0 == TOK_FLOAT || t0 == TOK_STRING || t0 == TOK_NULL) && (t1 == TOK_COMMA || t1 == TOK_RPAREN);
            ASTExpr* v = lit ? parse_primary(ps) : parse_expr(ps);
            if (!v) { ok = false; break; }
            n->insert_stmt.values[total + count++] = v;
        } while (match(ps, TOK_COMMA));
        if (ok && !match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the values", peek(ps)); ok = false; }
        if (ok && n->insert_stmt.num_rows > 0 && count != n->insert_stmt.num_values) {
            parse_fail(ps, "Every row of VALUES must have the same number of values", peek(ps));
            ok = false;
        }
        if (!ok) {
            for (int i = 0; i < count; i++) ast_expr_free(n->insert_stmt.values[total + i]);
            return;
        }
        if (n->insert_stmt.num_rows == 0) n->insert_stmt.num_values = count;
        total += count;
        n->insert_stmt.num_rows++;
    } while (match(ps, TOK_COMMA));
    if (match(ps, TOK_AS)) {                                      // MySQL 8: VALUES (...) AS nuovo [(colonne)]
        Token a = consume(ps);
        if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected an alias after AS", a); return; }
        copy_text(ps, n->insert_stmt.row_alias, sizeof(n->insert_stmt.row_alias), a.text);
        if (peek(ps).type == TOK_LPAREN) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); expect(ps, TOK_RPAREN); }
    }
    parse_on_duplicate(ps, n);
}

// UPDATE t SET col = espr {, col = espr} [WHERE condizione]

// ── UPDATE / DELETE di MySQL con più tabelle o ORDER BY / LIMIT: parti come testo ──

// fine della parte corrente: la prima parola fra stops (a profondità 0 di parentesi), ';' o la fine
static int scan_until(ParserState* ps, int from, const char* const* stops, int nstops) {
    int depth = 0, i = from;
    for (; i < ps->tokens->count; i++) {
        const Token* t = &ps->tokens->tokens[i];
        if (t->type == TOK_EOF || (t->type == TOK_SEMICOLON && depth == 0)) break;
        if (t->type == TOK_LPAREN) depth++;
        else if (t->type == TOK_RPAREN) { if (depth == 0) break; depth--; }
        else if (depth == 0 && t->text && t->type != TOK_STRING)
            for (int k = 0; k < nstops; k++) if (!strcasecmp(t->text, stops[k])) return i;
    }
    return i;
}

static char* text_of(ParserState* ps, int from, int to) {
    if (to <= from) return NULL;
    char* buf = sv_malloc(SV_MAX_SQL_LEN);
    if (!buf) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    if (!tokens_text(ps, from, to, buf, SV_MAX_SQL_LEN)) { free(buf); parse_fail(ps, "Statement is too long", peek(ps)); return NULL; }
    char* r = sv_strdup(buf);
    free(buf);
    return r;
}

// [WHERE ...] [ORDER BY ... ] [LIMIT ...] in coda: testo
static void tail_texts(ParserState* ps, char** where, char** order_limit) {
    static const char* const ST[] = { "ORDER", "LIMIT" };
    if (match(ps, TOK_WHERE)) {
        int start = ps->pos, end = scan_until(ps, start, ST, 2);
        *where = text_of(ps, start, end);
        ps->pos = end;
    }
    if (peek(ps).type == TOK_ORDER || peek(ps).type == TOK_LIMIT) {
        int start = ps->pos, end = scan_until(ps, start, NULL, 0);
        *order_limit = text_of(ps, start, end);
        ps->pos = end;
    }
}

// DELETE dopo la parola DELETE: la forma semplice va nei campi di sempre, le altre come testo
static void parse_delete(ParserState* ps, ASTNode* n) {
    n->type = NODE_DELETE;
    while (ident_is(ps, "LOW_PRIORITY") || ident_is(ps, "QUICK") || ident_is(ps, "IGNORE")) consume(ps);
    static const char* const FROM_END[] = { "WHERE", "ORDER", "LIMIT" };
    if (!match(ps, TOK_FROM)) {                                  // DELETE a, b FROM ... WHERE ...
        do {
            Token t = consume(ps);
            if (t.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after DELETE", t); return; }
            if (!del_target_push(ps, n, t)) return;
            if (match(ps, TOK_DOT)) consume(ps);                 // a.*
        } while (match(ps, TOK_COMMA));
        if (!match(ps, TOK_FROM)) { parse_fail(ps, "Expected FROM", peek(ps)); return; }
        int start = ps->pos, end = scan_until(ps, start, FROM_END, 3);
        n->delete_stmt.multi_from = text_of(ps, start, end);
        ps->pos = end;
        tail_texts(ps, &n->delete_stmt.multi_where, &n->delete_stmt.order_limit);
        sv_strlcpy(n->delete_stmt.table_name, sizeof(n->delete_stmt.table_name), n->delete_stmt.targets[0]);
        return;
    }
    int tstart = ps->pos;
    Token tn = table_tok(ps);
    if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after DELETE FROM", tn); return; }
    copy_text(ps, n->delete_stmt.table_name, sizeof(n->delete_stmt.table_name), tn.text);
    if (peek(ps).type == TOK_COMMA || ident_is(ps, "USING")) {   // DELETE FROM a, b USING t1 a, t2 b WHERE ...
        ps->pos = tstart;
        do {
            Token t = consume(ps);
            if (t.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", t); return; }
            if (!del_target_push(ps, n, t)) return;
            if (match(ps, TOK_DOT)) consume(ps);
        } while (match(ps, TOK_COMMA));
        if (!ident_is(ps, "USING")) { parse_fail(ps, "Expected USING", peek(ps)); return; }
        consume(ps);
        int start = ps->pos, end = scan_until(ps, start, FROM_END, 3);
        n->delete_stmt.multi_from = text_of(ps, start, end);
        ps->pos = end;
        tail_texts(ps, &n->delete_stmt.multi_where, &n->delete_stmt.order_limit);
        return;
    }
    bool alias = match(ps, TOK_AS) || (peek(ps).type == TOK_IDENTIFIER && !ident_is(ps, "USING"));
    if (alias || (ps->result->success && peek(ps).type != TOK_WHERE && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF)) {
        // DELETE FROM t x WHERE ... / ORDER BY / LIMIT: come testo
        ps->pos = tstart;
        int end = scan_until(ps, tstart, FROM_END, 3);
        n->delete_stmt.multi_from = text_of(ps, tstart, end);
        ps->pos = end;
        // l'alias (se c'è) è la tabella da cui cancellare
        Token tg = tn;
        if (end - tstart >= 2) {
            const Token* last = &ps->tokens->tokens[end - 1];
            if (last->type == TOK_IDENTIFIER && end - 1 > tstart) tg = *last;
        }
        if (!del_target_push(ps, n, tg)) return;
        tail_texts(ps, &n->delete_stmt.multi_where, &n->delete_stmt.order_limit);
        return;
    }
    if (ps->result->success && match(ps, TOK_WHERE)) {
        int wstart = ps->pos;
        n->delete_stmt.where = parse_expr(ps);
        if (ps->result->success && (peek(ps).type == TOK_ORDER || peek(ps).type == TOK_LIMIT)) {   // ... WHERE x ORDER BY / LIMIT
            n->delete_stmt.multi_where = text_of(ps, wstart, ps->pos);
            n->delete_stmt.multi_from = sv_strdup(n->delete_stmt.table_name);
            if (!del_target_push(ps, n, tn)) return;
            int start = ps->pos, end = scan_until(ps, start, NULL, 0);
            n->delete_stmt.order_limit = text_of(ps, start, end);
            ps->pos = end;
        }
    }
}

static void parse_update(ParserState* ps, ASTNode* n) {
    n->type = NODE_UPDATE;
    while (ident_is(ps, "LOW_PRIORITY") || ident_is(ps, "IGNORE")) consume(ps);
    int tstart = ps->pos;
    Token tn = table_tok(ps);
    if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after UPDATE", tn); return; }
    copy_text(ps, n->update_stmt.table_name, sizeof(n->update_stmt.table_name), tn.text);
    if (peek(ps).type != TOK_SET) {                              // MySQL: UPDATE t1 a JOIN t2 b ON ... SET ...
        static const char* const ST[] = { "SET" };
        int end = scan_until(ps, tstart, ST, 1);
        n->update_stmt.multi_from = text_of(ps, tstart, end);
        ps->pos = end;
    }
    if (!match(ps, TOK_SET)) { parse_fail(ps, "Expected SET", peek(ps)); return; }
    do {
        if (!upd_set_room(ps, n)) return;
        Token cn = consume(ps);
        if (cn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in SET", cn); return; }
        Token col = cn;
        char qual[64] = "";
        if (match(ps, TOK_DOT)) {                     // tabella.colonna
            copy_text(ps, qual, sizeof(qual), cn.text);
            col = consume(ps);
            if (col.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in SET", col); return; }
        }
        if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '=' in SET", peek(ps)); return; }
        int vstart = ps->pos;
        ASTExpr* v = parse_expr(ps);
        if (!v) return;
        int k = n->update_stmt.num_sets++;
        copy_text(ps, n->update_stmt.set_cols[k], sizeof(n->update_stmt.set_cols[k]), col.text);
        memcpy(n->update_stmt.set_tables[k], qual, sizeof(qual));
        n->update_stmt.set_exprs[k] = v;
        n->update_stmt.set_texts[k] = NULL;
        if (n->update_stmt.multi_from) n->update_stmt.set_texts[k] = text_of(ps, vstart, ps->pos);
    } while (match(ps, TOK_COMMA));
    if (n->update_stmt.multi_from) { tail_texts(ps, &n->update_stmt.multi_where, &n->update_stmt.order_limit); return; }
    int wstart = -1;
    if (match(ps, TOK_WHERE)) { wstart = ps->pos; n->update_stmt.where = parse_expr(ps); }
    if (ps->result->success && (peek(ps).type == TOK_ORDER || peek(ps).type == TOK_LIMIT)) {   // UPDATE t SET ... ORDER BY / LIMIT
        n->update_stmt.multi_from = sv_strdup(n->update_stmt.table_name);
        if (wstart >= 0) n->update_stmt.multi_where = text_of(ps, wstart, ps->pos);
        int start = ps->pos, end = scan_until(ps, start, NULL, 0);
        n->update_stmt.order_limit = text_of(ps, start, end);
        ps->pos = end;
        // i testi delle espressioni: dal formato dell'AST
        for (int k = 0; k < n->update_stmt.num_sets; k++) {
            char buf[4096];
            ast_expr_format(n->update_stmt.set_exprs[k], buf, sizeof(buf));
            n->update_stmt.set_texts[k] = sv_strdup(buf);
        }
    }
}

// ── trigger ──

static bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap);
static void trig_stmts_free(TrigStmt** v, int n);

static void trig_stmt_free(TrigStmt* t) {
    if (!t) return;
    free_node(t->sql);
    ast_expr_free(t->expr);
    ast_expr_free(t->cond);
    for (int i = 0; t->exprs && i < t->nnames; i++) ast_expr_free(t->exprs[i]);
    free(t->exprs);
    free(t->names);
    free(t->vdef);
    free(t->conds);
    trig_stmts_free(t->then_v, t->nthen);
    trig_stmts_free(t->else_v, t->nelse);
    free(t);
}

static void trig_stmts_free(TrigStmt** v, int n) {
    for (int i = 0; i < n; i++) trig_stmt_free(v[i]);
    free(v);
}

void trig_program_free(TrigProgram* p) {
    if (!p) return;
    ast_expr_free(p->when);
    trig_stmts_free(p->v, p->n);
    free(p->of_cols);
    free(p);
}

static bool trig_push(ParserState* ps, TrigStmt*** v, int* n, TrigStmt* t) {
    TrigStmt** nv = sv_realloc(*v, sizeof(TrigStmt*) * (size_t)(*n + 1));
    if (!nv) { trig_stmt_free(t); parse_fail(ps, "Out of memory", peek(ps)); return false; }
    *v = nv;
    (*v)[(*n)++] = t;
    return true;
}

static ASTNode* parse_statement(ParserState* ps);
static TrigStmt* parse_trig_stmt(ParserState* ps);
static bool stmt_take_quals(ParserState* ps, ASTNode* stmt);
static char* text_dup(ParserState* ps, int from, int to);
static void parse_column_def(ParserState* ps, ASTNode* n);

// istruzioni fino a una delle parole di chiusura (END, ELSE, ELSEIF), ciascuna seguita da ';'
static void parse_trig_list(ParserState* ps, TrigStmt*** v, int* n) {
    while (ps->result->success) {
        Token t = peek(ps);
        if (t.type == TOK_EOF) { parse_fail(ps, "Expected END to close the trigger body", t); return; }
        if (t.type == TOK_END || t.type == TOK_ELSE || ident_is(ps, "ELSEIF") || ident_is(ps, "UNTIL") || t.type == TOK_WHEN) return;
        if (t.type == TOK_SEMICOLON) { consume(ps); continue; }
        TrigStmt* st = parse_trig_stmt(ps);
        if (!st) return;
        if (!trig_push(ps, v, n, st)) return;
        if (!match(ps, TOK_SEMICOLON) && peek(ps).type != TOK_END) { parse_fail(ps, "Expected ';' after the statement in the trigger", peek(ps)); return; }
    }
}

// IF ... THEN ... {ELSEIF ... THEN ...} [ELSE ...] END IF  (IF già consumato)
static TrigStmt* parse_trig_if(ParserState* ps) {
    TrigStmt* t = sv_calloc(1, sizeof(TrigStmt));
    if (!t) return NULL;
    t->kind = TS_IF;
    t->cond = parse_expr(ps);
    if (!t->cond || !match(ps, TOK_THEN)) { if (ps->result->success) parse_fail(ps, "Expected THEN after the IF condition", peek(ps)); trig_stmt_free(t); return NULL; }
    parse_trig_list(ps, &t->then_v, &t->nthen);
    if (!ps->result->success) { trig_stmt_free(t); return NULL; }
    if (ident_is(ps, "ELSEIF")) {
        consume(ps);
        TrigStmt* inner = parse_trig_if(ps);           // consuma anche END IF
        if (!inner || !trig_push(ps, &t->else_v, &t->nelse, inner)) { trig_stmt_free(t); return NULL; }
        return t;
    }
    if (match(ps, TOK_ELSE)) {
        parse_trig_list(ps, &t->else_v, &t->nelse);
        if (!ps->result->success) { trig_stmt_free(t); return NULL; }
    }
    if (!match(ps, TOK_END) || !(ident_is(ps, "IF") || peek(ps).type == TOK_IDENTIFIER)) {
        parse_fail(ps, "Expected END IF", peek(ps));
        trig_stmt_free(t);
        return NULL;
    }
    if (!ident_is(ps, "IF")) { parse_fail(ps, "Expected END IF", peek(ps)); trig_stmt_free(t); return NULL; }
    consume(ps);
    return t;
}

static TrigStmt* trig_new(ParserState* ps, TrigStmtKind k) {
    TrigStmt* t = sv_calloc(1, sizeof(TrigStmt));
    if (!t) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    t->kind = k;
    return t;
}

static bool trig_add_name(ParserState* ps, TrigStmt* t, const char* name) {
    char (*nn)[64] = sv_realloc(t->names, sizeof(*t->names) * (size_t)(t->nnames + 1));
    if (!nn) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    t->names = nn;
    copy_text(ps, t->names[t->nnames++], 64, name);
    return true;
}

// nome di una variabile (anche @x) o NEW.colonna come destinazione di SET / INTO / FETCH
static bool parse_target(ParserState* ps, char* out, size_t n) {
    Token v = consume(ps);
    if (v.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a variable name", v); return false; }
    if ((!strcasecmp(v.text, "NEW") || !strcasecmp(v.text, "OLD")) && peek(ps).type == TOK_DOT) {
        consume(ps);
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name after NEW.", c); return false; }
        snprintf(out, n, "%s.%s", v.text, c.text);
        return true;
    }
    sv_strlcpy(out, n, v.text);
    return true;
}

// END WHILE / END LOOP / END REPEAT [etichetta]
static bool parse_end_of(ParserState* ps, const char* word, const char* label) {
    if (!match(ps, TOK_END) || !word_is(ps, word)) {
        char m[64];
        snprintf(m, sizeof(m), "Expected END %s", word);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    consume(ps);
    if (peek(ps).type == TOK_IDENTIFIER && label[0] && !strcasecmp(peek(ps).text, label)) consume(ps);
    return true;
}

// corpo di un ciclo / blocco fino alla parola di chiusura
static TrigStmt* parse_trig_body(ParserState* ps, TrigStmtKind k, const char* label) {
    TrigStmt* t = trig_new(ps, k);
    if (!t) return NULL;
    sv_strlcpy(t->label, sizeof(t->label), label);
    if (k == TS_WHILE) {
        t->cond = parse_expr(ps);
        if (!t->cond || !ident_is(ps, "DO")) { if (ps->result->success) parse_fail(ps, "Expected DO after the WHILE condition", peek(ps)); trig_stmt_free(t); return NULL; }
        consume(ps);
    }
    parse_trig_list(ps, &t->then_v, &t->nthen);
    if (!ps->result->success) { trig_stmt_free(t); return NULL; }
    bool ok = true;
    if (k == TS_BLOCK) {
        if (!match(ps, TOK_END)) { parse_fail(ps, "Expected END to close BEGIN", peek(ps)); ok = false; }
        else if (peek(ps).type == TOK_IDENTIFIER && label[0] && !strcasecmp(peek(ps).text, label)) consume(ps);
    } else if (k == TS_WHILE) ok = parse_end_of(ps, "WHILE", label);
    else if (k == TS_LOOP) ok = parse_end_of(ps, "LOOP", label);
    else if (k == TS_REPEAT) {
        if (!ident_is(ps, "UNTIL")) { parse_fail(ps, "Expected UNTIL in REPEAT", peek(ps)); ok = false; }
        else {
            consume(ps);
            t->cond = parse_expr(ps);
            ok = t->cond && parse_end_of(ps, "REPEAT", label);
        }
    }
    if (!ok) { trig_stmt_free(t); return NULL; }
    return t;
}

// CASE [x] WHEN v THEN istruzioni ... [ELSE istruzioni] END CASE  ->  IF x = v THEN ... ELSE IF ...
static TrigStmt* parse_trig_case(ParserState* ps) {
    ASTExpr* subject = NULL;
    if (peek(ps).type != TOK_WHEN) { subject = parse_expr(ps); if (!subject) return NULL; }
    TrigStmt* head = NULL;
    TrigStmt* tail = NULL;
    while (ps->result->success && match(ps, TOK_WHEN)) {
        ASTExpr* v = parse_expr(ps);
        if (!v) break;
        if (!match(ps, TOK_THEN)) { parse_fail(ps, "Expected THEN in CASE", peek(ps)); ast_expr_free(v); break; }
        TrigStmt* t = trig_new(ps, TS_IF);
        if (!t) { ast_expr_free(v); break; }
        t->cond = subject ? new_binary(OP_EQ, ast_expr_clone(subject), v) : v;
        parse_trig_list(ps, &t->then_v, &t->nthen);
        if (!head) head = t;
        else if (!trig_push(ps, &tail->else_v, &tail->nelse, t)) break;
        tail = t;
    }
    if (ps->result->success && !head) parse_fail(ps, "Expected WHEN in CASE", peek(ps));
    if (ps->result->success && match(ps, TOK_ELSE)) parse_trig_list(ps, &tail->else_v, &tail->nelse);
    if (ps->result->success && (!match(ps, TOK_END) || peek(ps).type != TOK_CASE)) parse_fail(ps, "Expected END CASE", peek(ps));
    else if (ps->result->success) consume(ps);
    ast_expr_free(subject);
    if (!ps->result->success) { trig_stmt_free(head); return NULL; }
    return head;
}

// DECLARE ...
static TrigStmt* parse_trig_declare(ParserState* ps) {
    // DECLARE {CONTINUE | EXIT | UNDO} HANDLER FOR condizioni istruzione
    if ((ident_is(ps, "CONTINUE") || ident_is(ps, "EXIT") || ident_is(ps, "UNDO")) && next_is(ps, 1, TOK_IDENTIFIER) &&
        !strcasecmp(ps->tokens->tokens[ps->pos + 1].text, "HANDLER")) {
        TrigStmt* t = trig_new(ps, TS_HANDLER);
        if (!t) return NULL;
        t->exit_handler = !ident_is(ps, "CONTINUE");
        consume(ps); consume(ps);
        if (!match(ps, TOK_FOR)) { parse_fail(ps, "Expected FOR after HANDLER", peek(ps)); trig_stmt_free(t); return NULL; }
        do {
            char c[16] = "";
            if (match(ps, TOK_NOT)) {
                if (!ident_is(ps, "FOUND")) { parse_fail(ps, "Expected NOT FOUND", peek(ps)); trig_stmt_free(t); return NULL; }
                consume(ps);
                snprintf(c, sizeof(c), "NOTFOUND");
            } else if (ident_is(ps, "SQLSTATE")) {
                consume(ps);
                if (ident_is(ps, "VALUE")) consume(ps);
                Token v = consume(ps);
                snprintf(c, sizeof(c), "%.5s", v.text ? v.text : "");
                if (!strcmp(c, "02000")) snprintf(c, sizeof(c), "NOTFOUND");
            } else {
                Token v = consume(ps);                     // SQLEXCEPTION, SQLWARNING, numero, nome di una CONDITION
                if (v.type == TOK_INTEGER) snprintf(c, sizeof(c), "%.15s", v.text);
                else if (v.text && (!strcasecmp(v.text, "SQLEXCEPTION") || !strcasecmp(v.text, "SQLWARNING")))
                    snprintf(c, sizeof(c), "%.15s", v.text), c[0] = 'S';
                else snprintf(c, sizeof(c), "SQLEXCEPTION");
                for (char* q = c; *q; q++) *q = (char)toupper((unsigned char)*q);
                if (!strcmp(c, "1329")) snprintf(c, sizeof(c), "NOTFOUND");
            }
            char (*nc)[16] = sv_realloc(t->conds, sizeof(*t->conds) * (size_t)(t->nconds + 1));
            if (!nc) { parse_fail(ps, "Out of memory", peek(ps)); trig_stmt_free(t); return NULL; }
            t->conds = nc;
            sv_strlcpy(t->conds[t->nconds++], 16, c);
        } while (match(ps, TOK_COMMA));
        TrigStmt* body = parse_trig_stmt(ps);
        if (!body || !trig_push(ps, &t->then_v, &t->nthen, body)) { trig_stmt_free(t); return NULL; }
        return t;
    }
    Token nm = consume(ps);
    if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a name after DECLARE", nm); return NULL; }
    // DECLARE c CURSOR FOR select
    if (ident_is(ps, "CURSOR")) {
        consume(ps);
        if (!match(ps, TOK_FOR) || !query_starts(ps, 0)) { parse_fail(ps, "Expected FOR SELECT after CURSOR", peek(ps)); return NULL; }
        TrigStmt* t = trig_new(ps, TS_CURSOR);
        if (!t) return NULL;
        copy_text(ps, t->label, sizeof(t->label), nm.text);
        t->sql = parse_select(ps);
        if (!t->sql || !ps->result->success) { trig_stmt_free(t); return NULL; }
        return t;
    }
    // DECLARE nome CONDITION FOR ...: un nome per un errore (gli handler lo trattano come SQLEXCEPTION)
    if (ident_is(ps, "CONDITION")) {
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF && peek(ps).type != TOK_END) consume(ps);
        return trig_new(ps, TS_NOOP);
    }
    // DECLARE v1 [, v2 ...] tipo [DEFAULT espr]
    TrigStmt* t = trig_new(ps, TS_DECLARE);
    if (!t) return NULL;
    if (!trig_add_name(ps, t, nm.text)) { trig_stmt_free(t); return NULL; }
    while (match(ps, TOK_COMMA)) {
        Token v = consume(ps);
        if (v.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a variable name", v); trig_stmt_free(t); return NULL; }
        if (!trig_add_name(ps, t, v.text)) { trig_stmt_free(t); return NULL; }
    }
    t->vdef = sv_calloc(1, sizeof(ColumnDef));
    if (!t->vdef) { parse_fail(ps, "Out of memory", peek(ps)); trig_stmt_free(t); return NULL; }
    t->vdef->nullable = true;
    if (!parse_type_spec(ps, t->vdef)) { if (ps->result->success) parse_fail(ps, "Expected the type of the variable", peek(ps)); trig_stmt_free(t); return NULL; }
    // attributi del tipo che MySQL accetta anche qui (CHARACTER SET, COLLATE)
    for (int g = 0; g < 8; g++) {
        if (ident_is(ps, "CHARACTER") || ident_is(ps, "CHARSET") || ident_is(ps, "COLLATE")) {
            if (ident_is(ps, "CHARACTER")) consume(ps);
            consume(ps);
            if (peek(ps).type == TOK_SET) consume(ps);
            consume(ps);
        } else break;
    }
    if (ident_is(ps, "DEFAULT")) {
        consume(ps);
        t->expr = parse_expr(ps);
        if (!t->expr) { trig_stmt_free(t); return NULL; }
    }
    return t;
}

static TrigStmt* parse_trig_stmt(ParserState* ps) {
    // etichetta: nome: BEGIN | WHILE | REPEAT | LOOP
    char label[64] = "";
    if (peek(ps).type == TOK_IDENTIFIER && next_is(ps, 1, TOK_COLON)) {
        copy_text(ps, label, sizeof(label), consume(ps).text);
        consume(ps);
    }
    if (peek(ps).type == TOK_BEGIN) {
        consume(ps);
        if (ident_is(ps, "WORK") || peek(ps).type == TOK_TRANSACTION) { parse_fail(ps, "Transactions cannot be started inside a routine", peek(ps)); return NULL; }
        return parse_trig_body(ps, TS_BLOCK, label);
    }
    if (ident_is(ps, "WHILE"))  { consume(ps); return parse_trig_body(ps, TS_WHILE, label); }
    if (ident_is(ps, "REPEAT") && !next_is(ps, 1, TOK_LPAREN)) { consume(ps); return parse_trig_body(ps, TS_REPEAT, label); }
    if (ident_is(ps, "LOOP"))   { consume(ps); return parse_trig_body(ps, TS_LOOP, label); }
    if (label[0]) { parse_fail(ps, "A label must be followed by BEGIN, WHILE, REPEAT or LOOP", peek(ps)); return NULL; }
    if (ident_is(ps, "IF") && !next_is(ps, 1, TOK_LPAREN)) { consume(ps); return parse_trig_if(ps); }
    if (ident_is(ps, "IF") && next_is(ps, 1, TOK_LPAREN)) {
        // IF (cond) THEN ...: la condizione fra parentesi è un'espressione come un'altra
        int save = ps->pos;
        consume(ps);
        TrigStmt* r = parse_trig_if(ps);
        if (r || !ps->result->success) return r;
        ps->pos = save;
    }
    if (peek(ps).type == TOK_CASE) { consume(ps); return parse_trig_case(ps); }
    if (ident_is(ps, "DECLARE")) { consume(ps); return parse_trig_declare(ps); }
    if (ident_is(ps, "LEAVE") || ident_is(ps, "ITERATE")) {
        TrigStmt* t = trig_new(ps, ident_is(ps, "LEAVE") ? TS_LEAVE : TS_ITERATE);
        if (!t) return NULL;
        consume(ps);
        Token l = consume(ps);
        if (l.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a label", l); trig_stmt_free(t); return NULL; }
        copy_text(ps, t->label, sizeof(t->label), l.text);
        return t;
    }
    if (ident_is(ps, "RETURN")) {
        consume(ps);
        TrigStmt* t = trig_new(ps, TS_RETURN);
        if (!t) return NULL;
        t->expr = parse_expr(ps);
        if (!t->expr) { trig_stmt_free(t); return NULL; }
        return t;
    }
    if (ident_is(ps, "OPEN") || ident_is(ps, "CLOSE")) {
        TrigStmt* t = trig_new(ps, ident_is(ps, "OPEN") ? TS_OPEN : TS_CLOSE);
        if (!t) return NULL;
        consume(ps);
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a cursor name", c); trig_stmt_free(t); return NULL; }
        copy_text(ps, t->label, sizeof(t->label), c.text);
        return t;
    }
    if (ident_is(ps, "FETCH")) {                         // FETCH [[NEXT] FROM] c INTO v1, v2
        consume(ps);
        if (ident_is(ps, "NEXT")) consume(ps);
        match(ps, TOK_FROM);
        TrigStmt* t = trig_new(ps, TS_FETCH);
        if (!t) return NULL;
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a cursor name", c); trig_stmt_free(t); return NULL; }
        copy_text(ps, t->label, sizeof(t->label), c.text);
        if (!match(ps, TOK_INTO)) { parse_fail(ps, "Expected INTO after FETCH", peek(ps)); trig_stmt_free(t); return NULL; }
        do {
            char nm[64];
            if (!parse_target(ps, nm, sizeof(nm)) || !trig_add_name(ps, t, nm)) { trig_stmt_free(t); return NULL; }
        } while (match(ps, TOK_COMMA));
        return t;
    }
    if (ident_is(ps, "RESIGNAL")) {                      // RESIGNAL: ripropone l'errore che l'handler ha intercettato
        consume(ps);
        TrigStmt* t = trig_new(ps, TS_SIGNAL);
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF && peek(ps).type != TOK_END) consume(ps);
        return t;
    }
    TrigStmt* t = sv_calloc(1, sizeof(TrigStmt));
    if (!t) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    if (peek(ps).type == TOK_SET) {
        // SET v = espr [, @x = espr, NEW.c = espr ...]
        consume(ps);
        t->kind = TS_ASSIGN;
        do {
            char nm[64];
            // prima lo spazio per l'espressione (NULL), poi il nome: se il SET è incompleto trig_stmt_free
            // libera exprs[0 .. nnames-1] senza leggere oltre l'array (trovato dal fuzzer)
            ASTExpr** ne = sv_realloc(t->exprs, sizeof(ASTExpr*) * (size_t)(t->nnames + 1));
            if (!ne) { parse_fail(ps, "Out of memory", peek(ps)); trig_stmt_free(t); return NULL; }
            t->exprs = ne;
            t->exprs[t->nnames] = NULL;
            if (!parse_target(ps, nm, sizeof(nm)) || !trig_add_name(ps, t, nm)) { trig_stmt_free(t); return NULL; }
            if (!match(ps, TOK_EQ) && !match(ps, TOK_ASSIGN)) { parse_fail(ps, "Expected '=' in SET", peek(ps)); trig_stmt_free(t); return NULL; }
            t->exprs[t->nnames - 1] = parse_expr(ps);
            if (!t->exprs[t->nnames - 1]) { trig_stmt_free(t); return NULL; }
        } while (match(ps, TOK_COMMA));
        if (t->nnames == 1 && !strncasecmp(t->names[0], "NEW.", 4)) {      // SET NEW.c = x: la forma dei trigger
            t->kind = TS_SET;
            sv_strlcpy(t->col, sizeof(t->col), t->names[0] + 4);
            t->expr = t->exprs[0];
            free(t->exprs); t->exprs = NULL;
            free(t->names); t->names = NULL;
            t->nnames = 0;
        }
        return t;
    }
    if (peek(ps).type == TOK_SET) {                     // SET NEW.colonna = espressione
        consume(ps);
        Token q = consume(ps);
        if (q.type != TOK_IDENTIFIER || strcasecmp(q.text, "NEW") || !match(ps, TOK_DOT)) {
            parse_fail(ps, "In a trigger SET can only change NEW.column", q);
            free(t);
            return NULL;
        }
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name after NEW.", c); free(t); return NULL; }
        copy_text(ps, t->col, sizeof(t->col), c.text);
        if (!match(ps, TOK_EQ) && !match(ps, TOK_ASSIGN)) { parse_fail(ps, "Expected '=' in SET", peek(ps)); free(t); return NULL; }
        t->kind = TS_SET;
        t->expr = parse_expr(ps);
        if (!t->expr) { free(t); return NULL; }
        return t;
    }
    if (ident_is(ps, "SIGNAL") || ident_is(ps, "RAISE")) {
        // SIGNAL [SQLSTATE ['VALUE'] '45000'] [SET MESSAGE_TEXT =] 'messaggio'   |   RAISE 'messaggio'
        consume(ps);
        if (ident_is(ps, "SQLSTATE")) {
            consume(ps);
            if (ident_is(ps, "VALUE")) consume(ps);
            if (peek(ps).type == TOK_STRING) consume(ps);
        }
        if (peek(ps).type == TOK_SET) {
            consume(ps);
            if (!ident_is(ps, "MESSAGE_TEXT")) { parse_fail(ps, "Expected MESSAGE_TEXT", peek(ps)); free(t); return NULL; }
            consume(ps);
            if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '=' after MESSAGE_TEXT", peek(ps)); free(t); return NULL; }
        }
        t->kind = TS_SIGNAL;
        if (peek(ps).type == TOK_SEMICOLON || peek(ps).type == TOK_END) {
            t->expr = new_expr(EXPR_STRING);
            if (t->expr) t->expr->str_val = sv_strdup("Error raised by a trigger");
        } else {
            t->expr = parse_expr(ps);
        }
        if (!t->expr) { free(t); return NULL; }
        return t;
    }
    Token k = peek(ps);
    // CREATE / DROP TEMPORARY TABLE, e DROP TABLE (solo delle tabelle TEMPORARY: controllato all'esecuzione)
    bool temp_ddl = ((k.type == TOK_CREATE || k.type == TOK_DROP) && next_is(ps, 1, TOK_IDENTIFIER) &&
                     !strcasecmp(ps->tokens->tokens[ps->pos + 1].text, "TEMPORARY")) ||
                    (k.type == TOK_DROP && next_is(ps, 1, TOK_TABLE));
    if (k.type != TOK_INSERT && k.type != TOK_UPDATE && k.type != TOK_DELETE && !query_starts(ps, 0) && !ident_is(ps, "CALL") &&
        !ident_is(ps, "REPLACE") && !temp_ddl && k.type != TOK_TRUNCATE) {
        parse_fail(ps, "A routine can contain SELECT [INTO], INSERT, UPDATE, DELETE, CALL, DECLARE, SET, IF, CASE, WHILE, "
                       "REPEAT, LOOP, LEAVE, ITERATE, RETURN, cursors, handlers, SIGNAL and CREATE / DROP TEMPORARY TABLE", k);
        free(t);
        return NULL;
    }
    t->kind = TS_SQL;
    // i nomi qualificati di ogni istruzione del corpo valgono per lei (INSERT INTO altro.t: gira in altro, rt_exec)
    QualSave qs;
    qual_save(ps, &qs);
    ps->qual_db[0] = '\0'; ps->plain_table = false; ps->first_qualified = false; ps->ndbs = 0; ps->ntables = 0;
    t->sql = parse_statement(ps);
    bool quals = !t->sql || stmt_take_quals(ps, t->sql);
    qual_restore(ps, &qs);
    if (!quals) parse_fail(ps, "Out of memory", peek(ps));
    if (!t->sql || !ps->result->success) { trig_stmt_free(t); return NULL; }
    return t;
}

// [OF colonne] [FOR EACH ROW | STATEMENT] [WHEN (condizione)] corpo
static void parse_trigger_rest(ParserState* ps, TrigProgram* p) {
    p->for_each_row = true;
    if (ident_is(ps, "OF")) {
        consume(ps);
        do {
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name after OF", c); return; }
            if (p->n_of >= SV_MAX_COLUMNS) {
                char m[60]; snprintf(m, sizeof(m), "Too many columns after OF (max %d)", SV_MAX_COLUMNS);
                parse_fail(ps, m, c); return;
            }
            if (!names_push(ps, &p->of_cols, &p->n_of, &p->cap_of, c.text)) { parse_fail(ps, "Out of memory", c); return; }
        } while (match(ps, TOK_COMMA));
    }
    if (match(ps, TOK_FOR)) {
        match(ps, TOK_EACH);
        if (match(ps, TOK_ROW)) p->for_each_row = true;
        else if (ident_is(ps, "STATEMENT")) { consume(ps); p->for_each_row = false; }
        else { parse_fail(ps, "Expected ROW or STATEMENT after FOR EACH", peek(ps)); return; }
    }
    if (match(ps, TOK_WHEN)) {
        bool par = match(ps, TOK_LPAREN);
        p->when = parse_expr(ps);
        if (!p->when) return;
        if (par && !match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the WHEN condition", peek(ps)); return; }
    }
    if (match(ps, TOK_BEGIN)) {
        parse_trig_list(ps, &p->v, &p->n);
        if (ps->result->success && !match(ps, TOK_END)) parse_fail(ps, "Expected END to close the trigger body", peek(ps));
    } else {
        TrigStmt* st = parse_trig_stmt(ps);
        if (st) trig_push(ps, &p->v, &p->n, st);
    }
}

TrigProgram* parser_parse_trigger(TokenList* tokens) {
    TrigProgram* p = sv_calloc(1, sizeof(TrigProgram));
    if (!p) return NULL;
    ParseResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    ParserState ps = { .tokens = tokens, .pos = 0, .result = &r };
    parse_trigger_rest(&ps, p);
    match(&ps, TOK_SEMICOLON);
    if (r.success && peek(&ps).type != TOK_EOF) parse_fail(&ps, "Unexpected text after the trigger body", peek(&ps));
    p->success = r.success;
    sv_strlcpy(p->error, sizeof(p->error), r.error);
    return p;
}

// caratteristiche MySQL di una procedura fra i parametri e il corpo (ignorate):
// COMMENT '...', [NOT] DETERMINISTIC, LANGUAGE SQL, CONTAINS SQL, NO SQL, READS / MODIFIES SQL DATA, SQL SECURITY x
static void skip_routine_traits(ParserState* ps) {
    for (int guard = 0; guard < 16; guard++) {
        if (ident_is(ps, "COMMENT") && next_is(ps, 1, TOK_STRING)) { consume(ps); consume(ps); }
        else if (ident_is(ps, "DETERMINISTIC")) consume(ps);
        else if (peek(ps).type == TOK_NOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); consume(ps); }
        else if (ident_is(ps, "LANGUAGE") || ident_is(ps, "CONTAINS") || ident_is(ps, "NO")) { consume(ps); consume(ps); }
        else if (ident_is(ps, "READS") || ident_is(ps, "MODIFIES")) { consume(ps); consume(ps); consume(ps); }
        else if (ident_is(ps, "SQL") && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); consume(ps); consume(ps); }
        else return;
    }
}

TrigProgram* parser_parse_procedure(TokenList* tokens, int start) {
    TrigProgram* p = sv_calloc(1, sizeof(TrigProgram));
    if (!p) return NULL;
    ParseResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    ParserState ps = { .tokens = tokens, .pos = start, .result = &r };
    p->for_each_row = false;
    skip_routine_traits(&ps);
    if (match(&ps, TOK_BEGIN)) {
        parse_trig_list(&ps, &p->v, &p->n);
        if (r.success && !match(&ps, TOK_END)) parse_fail(&ps, "Expected END to close the procedure body", peek(&ps));
    } else {
        TrigStmt* st = parse_trig_stmt(&ps);
        if (st) trig_push(&ps, &p->v, &p->n, st);
    }
    match(&ps, TOK_SEMICOLON);
    if (r.success && peek(&ps).type != TOK_EOF) parse_fail(&ps, "Unexpected text after the procedure body", peek(&ps));
    p->success = r.success;
    sv_strlcpy(p->error, sizeof(p->error), r.error);
    return p;
}

// (parametri) [RETURNS tipo] caratteristiche corpo  — da ps->pos (sul '(')
static void parse_routine_def(ParserState* ps, RoutineDef* d) {
    if (!expect(ps, TOK_LPAREN)) return;
    if (!match(ps, TOK_RPAREN)) {
        do {
            if (d->nparams >= SV_MAX_ROUTINE_PARAMS) {
                char m[60]; snprintf(m, sizeof(m), "Too many parameters (max %d)", SV_MAX_ROUTINE_PARAMS);
                parse_fail(ps, m, peek(ps)); return;
            }
            if (d->nparams >= d->cap_params) {
                int nc = d->cap_params ? d->cap_params * 2 : 8;
                RoutineParam* np = sv_realloc(d->params, sizeof(RoutineParam) * (size_t)nc);
                if (!np) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                d->params = np;
                d->cap_params = nc;
            }
            RoutineParam* p = &d->params[d->nparams];
            memset(p, 0, sizeof(*p));
            p->mode = PARAM_IN;
            if (match(ps, TOK_IN)) p->mode = PARAM_IN;
            else if (ident_is(ps, "OUT") && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); p->mode = PARAM_OUT; }
            else if (ident_is(ps, "INOUT") && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); p->mode = PARAM_INOUT; }
            if (d->is_function && p->mode != PARAM_IN) { parse_fail(ps, "Function parameters are IN only", peek(ps)); return; }
            Token nm = consume(ps);
            if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a parameter name", nm); return; }
            copy_text(ps, p->name, sizeof(p->name), nm.text);
            for (int k = 0; k < d->nparams; k++)
                if (!strcasecmp(d->params[k].name, p->name)) { parse_fail(ps, "Duplicate parameter", nm); return; }
            p->def.nullable = true;
            if (!parse_type_spec(ps, &p->def)) { if (ps->result->success) parse_fail(ps, "Expected the type of the parameter", peek(ps)); return; }
            while (ident_is(ps, "CHARACTER") || ident_is(ps, "CHARSET") || ident_is(ps, "COLLATE")) {
                if (ident_is(ps, "CHARACTER")) consume(ps);
                consume(ps);
                if (peek(ps).type == TOK_SET) consume(ps);
                consume(ps);
            }
            d->nparams++;
        } while (match(ps, TOK_COMMA));
        if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the parameters", peek(ps)); return; }
    }
    if (d->is_function) {
        if (!ident_is(ps, "RETURNS")) { parse_fail(ps, "Expected RETURNS after the parameters of a function", peek(ps)); return; }
        consume(ps);
        d->ret.nullable = true;
        if (!parse_type_spec(ps, &d->ret)) { if (ps->result->success) parse_fail(ps, "Expected the type after RETURNS", peek(ps)); return; }
        while (ident_is(ps, "CHARACTER") || ident_is(ps, "CHARSET") || ident_is(ps, "COLLATE")) {
            if (ident_is(ps, "CHARACTER")) consume(ps);
            consume(ps);
            if (peek(ps).type == TOK_SET) consume(ps);
            consume(ps);
        }
    }
    d->prog = sv_calloc(1, sizeof(TrigProgram));
    if (!d->prog) { parse_fail(ps, "Out of memory", peek(ps)); return; }
    skip_routine_traits(ps);
    TrigStmt* st = parse_trig_stmt(ps);                 // BEGIN ... END è un blocco come gli altri
    if (st) trig_push(ps, &d->prog->v, &d->prog->n, st);
}

void routine_def_free(RoutineDef* d) {
    if (!d) return;
    trig_program_free(d->prog);
    free(d->params);
    free(d);
}

RoutineDef* parser_parse_routine(TokenList* tokens, bool is_function) {
    RoutineDef* d = sv_calloc(1, sizeof(RoutineDef));
    if (!d) return NULL;
    d->is_function = is_function;
    ParseResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    ParserState ps = { .tokens = tokens, .pos = 0, .result = &r };
    parse_routine_def(&ps, d);
    match(&ps, TOK_SEMICOLON);
    if (r.success && peek(&ps).type != TOK_EOF) parse_fail(&ps, "Unexpected text after the routine body", peek(&ps));
    d->success = r.success;
    sv_strlcpy(d->error, sizeof(d->error), r.error);
    return d;
}

// CREATE PROCEDURE nome (parametri) corpo | CREATE FUNCTION nome (parametri) RETURNS tipo corpo:
// salvato come testo "(parametri) [RETURNS tipo] corpo"; is_function in create_trigger.before
// P4.1: CREATE EVENT [IF NOT EXISTS] nome ON SCHEDULE {AT t | EVERY n unità [STARTS t] [ENDS t]}
//   [ON COMPLETION [NOT] PRESERVE] [ENABLE | DISABLE | DISABLE ON SLAVE] [COMMENT 'x'] DO istruzione
// ALTER EVENT nome [ON SCHEDULE ...] [ON COMPLETION ...] [RENAME TO nome] [ENABLE | DISABLE] [COMMENT 'x'] [DO ...]
// DROP EVENT [IF EXISTS] nome. Il nome dopo la parola EVENT (e IF [NOT] EXISTS, già letti)
static const char* const EVENT_UNITS[] = { "SECOND", "MINUTE", "HOUR", "DAY", "WEEK", "MONTH", "QUARTER", "YEAR",
    "YEAR_MONTH", "DAY_HOUR", "DAY_MINUTE", "DAY_SECOND", "HOUR_MINUTE", "HOUR_SECOND", "MINUTE_SECOND", NULL };

static void parse_event(ParserState* ps, ASTNode* n, int op) {
    n->type = NODE_EVENT;
    n->event.op = op;
    n->event.preserve = n->event.status = -1;
    if (peek(ps).type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the event name", peek(ps)); return; }
    Token nm = table_tok(ps);                             // db.nome: lo statement gira in quel database
    if (!ps->result->success) return;
    copy_text(ps, n->event.name, sizeof(n->event.name), nm.text);
    if (op == 2) return;
    // i nomi qualificati del corpo (DO INSERT INTO altro.t) non spostano l'evento (qual_save)
    QualSave qs;
    qual_save(ps, &qs);
    for (;;) {
        if (peek(ps).type == TOK_ON && ps->pos + 1 < ps->tokens->count && ps->tokens->tokens[ps->pos + 1].text &&
            !strcasecmp(ps->tokens->tokens[ps->pos + 1].text, "SCHEDULE")) {
            consume(ps); consume(ps);
            n->event.has_schedule = true;
            if (word_is(ps, "AT")) {
                consume(ps);
                if (!(n->event.at = parse_expr(ps))) return;
            } else if (word_is(ps, "EVERY")) {
                consume(ps);
                if (!(n->event.every = parse_expr(ps))) return;
                Token u = consume(ps);
                int k = 0;
                while (EVENT_UNITS[k] && !(u.text && !strcasecmp(u.text, EVENT_UNITS[k]))) k++;
                if (!EVENT_UNITS[k]) { parse_fail(ps, "Expected the interval unit after EVERY (SECOND, MINUTE, HOUR, DAY, ...)", u); return; }
                snprintf(n->event.unit, sizeof(n->event.unit), "%s", EVENT_UNITS[k]);
                if (word_is(ps, "STARTS")) { consume(ps); if (!(n->event.starts = parse_expr(ps))) return; }
                if (word_is(ps, "ENDS")) { consume(ps); if (!(n->event.ends = parse_expr(ps))) return; }
            } else { parse_fail(ps, "Expected AT or EVERY after ON SCHEDULE", peek(ps)); return; }
        } else if (peek(ps).type == TOK_ON && ps->pos + 1 < ps->tokens->count && ps->tokens->tokens[ps->pos + 1].text &&
                   !strcasecmp(ps->tokens->tokens[ps->pos + 1].text, "COMPLETION")) {
            consume(ps); consume(ps);
            bool not = match(ps, TOK_NOT);
            if (!word_is(ps, "PRESERVE")) { parse_fail(ps, "Expected ON COMPLETION [NOT] PRESERVE", peek(ps)); return; }
            consume(ps);
            n->event.preserve = not ? 0 : 1;
        } else if (word_is(ps, "ENABLE")) {
            consume(ps);
            n->event.status = 1;
        } else if (word_is(ps, "DISABLE")) {
            consume(ps);
            n->event.status = 0;
            if (peek(ps).type == TOK_ON) {                    // DISABLE ON SLAVE / ON REPLICA
                consume(ps);
                consume(ps);
                n->event.status = 2;
            }
        } else if (word_is(ps, "COMMENT") && next_is(ps, 1, TOK_STRING)) {
            consume(ps);
            Token c = consume(ps);
            free(n->event.comment);
            n->event.comment = sv_strdup(c.text ? c.text : "");
            if (!n->event.comment) { parse_fail(ps, "Out of memory", c); return; }
        } else if (op == 1 && word_is(ps, "RENAME")) {
            consume(ps);
            if (!word_is(ps, "TO")) { parse_fail(ps, "Expected RENAME TO", peek(ps)); return; }
            consume(ps);
            Token rn = consume(ps);
            if (rn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the new event name", rn); return; }
            if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) {      // RENAME TO db.nome: solo lo stesso database
                if (strcasecmp(rn.text, qs.qual_db)) { parse_fail(ps, "Moving an event to another database is not supported", rn); return; }
                consume(ps);
                rn = consume(ps);
            }
            copy_text(ps, n->event.rename, sizeof(n->event.rename), rn.text);
        } else break;
    }
    if (op == 0 && !n->event.has_schedule) { parse_fail(ps, "Expected ON SCHEDULE after the event name", peek(ps)); return; }
    if (!word_is(ps, "DO")) {
        if (op == 0 || (peek(ps).type != TOK_EOF && peek(ps).type != TOK_SEMICOLON)) parse_fail(ps, "Expected DO and the statement of the event", peek(ps));
        return;
    }
    consume(ps);
    int start = ps->pos;
    TrigStmt* st = parse_trig_stmt(ps);                   // come il corpo di una procedura (anche BEGIN ... END)
    if (!st) { if (ps->result->success) parse_fail(ps, "Expected the statement of the event after DO", peek(ps)); return; }
    trig_stmt_free(st);
    qual_restore(ps, &qs);
    if (!ps->result->success) return;
    n->event.body = text_dup(ps, start, ps->pos);
}

static ASTNode* parse_create_procedure(ParserState* ps, ASTNode* n, bool is_function) {
    n->type = NODE_CREATE_PROCEDURE;
    n->create_trigger.before = is_function;
    Token nm = consume(ps);
    if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, is_function ? "Expected the function name" : "Expected the procedure name", nm); return n; }
    if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); nm = consume(ps); }   // db.nome
    copy_text(ps, n->create_trigger.name, sizeof(n->create_trigger.name), nm.text);
    int start = ps->pos;
    RoutineDef* d = sv_calloc(1, sizeof(RoutineDef));
    if (!d) { parse_fail(ps, "Out of memory", peek(ps)); return n; }
    d->is_function = is_function;
    QualSave qs;
    qual_save(ps, &qs);
    parse_routine_def(ps, d);
    qual_restore(ps, &qs);
    if (ps->result->success && is_function) {
        char rt[64];
        sv_strlcpy(rt, sizeof(rt), d->ret.sqltype[0] ? d->ret.sqltype : d->ret.type);
        snprintf(n->create_trigger.event, sizeof(n->create_trigger.event), "%.15s", rt);
    }
    routine_def_free(d);
    if (!ps->result->success) return n;
    char* body = sv_malloc(SV_MAX_SQL_LEN);
    if (!body) { parse_fail(ps, "Out of memory", peek(ps)); return n; }
    if (!tokens_text(ps, start, ps->pos, body, SV_MAX_SQL_LEN)) parse_fail(ps, "Routine is too long", peek(ps));
    else if (!(n->create_trigger.body = sv_strdup(body))) parse_fail(ps, "Out of memory", peek(ps));
    free(body);
    return n;
}

// testo SQL dei token [from, to) (malloc'd)
static char* text_dup(ParserState* ps, int from, int to) {
    char* buf = sv_malloc(SV_MAX_SQL_LEN);
    if (!buf) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    if (!tokens_text(ps, from, to, buf, SV_MAX_SQL_LEN)) { free(buf); parse_fail(ps, "Statement is too long", peek(ps)); return NULL; }
    char* r = sv_strdup(buf);
    free(buf);
    return r;
}

// testo di un'espressione (analizzata per controllarla e trovarne la fine)
static char* expr_text(ParserState* ps) {
    int st = ps->pos;
    ASTExpr* e = parse_expr(ps);
    if (!e) return NULL;
    ast_expr_free(e);
    return text_dup(ps, st, ps->pos);
}


// spazio per need colonne / valori in una clausola WHEN di MERGE
static bool merge_room(ParserState* ps, MergeWhen* w, int need) {
    if (need <= w->cap) return true;
    if (need > SV_MAX_COLUMNS) {
        char m[64];
        snprintf(m, sizeof(m), "Too many columns in MERGE (max %d)", SV_MAX_COLUMNS);
        parse_fail(ps, m, peek(ps));
        return false;
    }
    int nc = w->cap ? w->cap * 2 : 8;
    while (nc < need) nc *= 2;
    char (*c)[64] = sv_realloc(w->cols, sizeof(*c) * (size_t)nc);
    if (c) w->cols = c;
    char** v = c ? sv_realloc(w->vals, sizeof(char*) * (size_t)nc) : NULL;
    if (!v) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    w->vals = v;
    w->cap = nc;
    return true;
}

static void parse_merge(ParserState* ps, ASTNode* n) {
    n->type = NODE_MERGE;
    Token t = table_tok(ps);
    if (t.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the target table after MERGE INTO", t); return; }
    copy_text(ps, n->merge.target, sizeof(n->merge.target), t.text);
    parse_table_alias(ps, n->merge.talias, sizeof(n->merge.talias));
    if (!n->merge.talias[0]) sv_strlcpy(n->merge.talias, sizeof(n->merge.talias), n->merge.target);
    if (!ident_is(ps, "USING")) { parse_fail(ps, "Expected USING after the MERGE target", peek(ps)); return; }
    consume(ps);
    int st = ps->pos;
    if (peek(ps).type == TOK_LPAREN) {                    // (subquery) o (VALUES ...)
        int d = 0;
        do {
            Token x = consume(ps);
            if (x.type == TOK_EOF) { parse_fail(ps, "Expected ')' after the MERGE source", x); return; }
            if (x.type == TOK_LPAREN) d++; else if (x.type == TOK_RPAREN) d--;
        } while (d > 0);
    } else {
        Token src = table_tok(ps);
        if (src.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the source table after USING", src); return; }
    }
    int src_end = ps->pos;
    char sa[64] = "";
    parse_table_alias(ps, sa, sizeof(sa));
    if (sa[0]) sv_strlcpy(n->merge.salias, sizeof(n->merge.salias), sa);
    else if (ps->tokens->tokens[st].type == TOK_IDENTIFIER) sv_strlcpy(n->merge.salias, sizeof(n->merge.salias), ps->tokens->tokens[st].text);
    else { parse_fail(ps, "The MERGE source needs an alias", peek(ps)); return; }
    int cols_st = ps->pos;                               // alias(colonne)
    if (sa[0] && peek(ps).type == TOK_LPAREN) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); match(ps, TOK_RPAREN); }
    char* src = text_dup(ps, st, src_end);
    char* cols = ps->pos > cols_st ? text_dup(ps, cols_st, ps->pos) : NULL;
    if (!src) { free(cols); return; }
    size_t need = strlen(src) + strlen(sa[0] ? sa : n->merge.salias) + (cols ? strlen(cols) : 0) + 16;
    n->merge.source = sv_malloc(need);
    if (n->merge.source) snprintf(n->merge.source, need, "%s AS `%s`%s", src, n->merge.salias, cols ? cols : "");
    free(src); free(cols);
    if (!n->merge.source) { parse_fail(ps, "Out of memory", peek(ps)); return; }
    if (!match(ps, TOK_ON)) { parse_fail(ps, "Expected ON after the MERGE source", peek(ps)); return; }
    n->merge.on = expr_text(ps);
    if (!n->merge.on) return;
    while (ps->result->success && match(ps, TOK_WHEN)) {
        if (n->merge.nwhen >= 256) { parse_fail(ps, "Too many WHEN clauses (max 256)", peek(ps)); return; }
        if (n->merge.nwhen == n->merge.cap_when) {
            int nc = n->merge.cap_when ? n->merge.cap_when * 2 : 4;
            MergeWhen* g = sv_realloc(n->merge.when, sizeof(MergeWhen) * (size_t)nc);
            if (!g) { parse_fail(ps, "Out of memory", peek(ps)); return; }
            n->merge.when = g;
            n->merge.cap_when = nc;
        }
        MergeWhen* w = &n->merge.when[n->merge.nwhen++];
        memset(w, 0, sizeof(*w));
        bool not = match(ps, TOK_NOT);
        if (!ident_is(ps, "MATCHED")) { parse_fail(ps, "Expected MATCHED after WHEN", peek(ps)); return; }
        consume(ps);
        w->matched = !not;
        if (match(ps, TOK_BY)) {
            if (ident_is(ps, "TARGET") && not) consume(ps);
            else { parse_fail(ps, "WHEN NOT MATCHED BY SOURCE is not supported", peek(ps)); return; }
        }
        if (match(ps, TOK_AND)) { w->cond = expr_text(ps); if (!w->cond) return; }
        if (!match(ps, TOK_THEN)) { parse_fail(ps, "Expected THEN", peek(ps)); return; }
        if (w->matched && match(ps, TOK_UPDATE)) {
            w->kind = 0;
            if (!match(ps, TOK_SET)) { parse_fail(ps, "Expected SET after UPDATE", peek(ps)); return; }
            do {
                if (!merge_room(ps, w, w->n + 1)) return;
                Token c = consume(ps);
                if (c.type == TOK_IDENTIFIER && match(ps, TOK_DOT)) c = consume(ps);      // t.col
                if (c.type != TOK_IDENTIFIER || !match(ps, TOK_EQ)) { parse_fail(ps, "Expected column = value", c); return; }
                copy_text(ps, w->cols[w->n], 64, c.text);
                w->vals[w->n] = expr_text(ps);
                if (!w->vals[w->n]) return;
                w->n++;
            } while (match(ps, TOK_COMMA));
        } else if (w->matched && match(ps, TOK_DELETE)) {
            w->kind = 1;
        } else if (!w->matched && match(ps, TOK_INSERT)) {
            w->kind = 2;
            if (match(ps, TOK_LPAREN)) {
                w->has_cols = true;
                int k = 0;
                do {
                    Token c = consume(ps);
                    if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return; }
                    if (!merge_room(ps, w, k + 1)) return;
                    copy_text(ps, w->cols[k++], 64, c.text);
                    w->ncols = k;
                } while (match(ps, TOK_COMMA));
                if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')'", peek(ps)); return; }
            }
            if (!match(ps, TOK_VALUES) || !match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected VALUES (...) after INSERT", peek(ps)); return; }
            do {
                if (!merge_room(ps, w, w->n + 1)) return;
                w->vals[w->n] = expr_text(ps);
                if (!w->vals[w->n]) return;
                w->n++;
            } while (match(ps, TOK_COMMA));
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the values", peek(ps)); return; }
        } else {
            parse_fail(ps, w->matched ? "Expected UPDATE or DELETE after WHEN MATCHED THEN" : "Expected INSERT after WHEN NOT MATCHED THEN", peek(ps));
            return;
        }
    }
    if (ps->result->success && n->merge.nwhen == 0) parse_fail(ps, "Expected WHEN in MERGE", peek(ps));
}

// opzioni di CREATE / ALTER SEQUENCE
static void parse_seq_options(ParserState* ps, ASTNode* n) {
    while (ps->result->success && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
        bool neg;
        #define SEQ_NUM(dst) do { neg = match(ps, TOK_MINUS); Token v = consume(ps); \
            if (v.type != TOK_INTEGER) { parse_fail(ps, "Expected a number", v); return; } dst = atoll(v.text) * (neg ? -1 : 1); } while (0)
        if (match(ps, TOK_AS)) { ColumnDef d; memset(&d, 0, sizeof(d)); parse_type_spec(ps, &d); continue; }
        if (ident_is(ps, "START")) { consume(ps); if (ident_is(ps, "WITH")) consume(ps); SEQ_NUM(n->seq.start); n->seq.has_start = true; continue; }
        if (ident_is(ps, "INCREMENT")) { consume(ps); match(ps, TOK_BY); SEQ_NUM(n->seq.inc); n->seq.has_inc = true; continue; }
        if (ident_is(ps, "MINVALUE")) { consume(ps); SEQ_NUM(n->seq.minv); n->seq.has_min = true; continue; }
        if (ident_is(ps, "MAXVALUE")) { consume(ps); SEQ_NUM(n->seq.maxv); n->seq.has_max = true; continue; }
        if (ident_is(ps, "NO") || ident_is(ps, "NOMINVALUE") || ident_is(ps, "NOMAXVALUE") || ident_is(ps, "NOCYCLE") || ident_is(ps, "NOCACHE")) {
            bool no = ident_is(ps, "NO");
            Token w = consume(ps);
            if (no) w = consume(ps);
            if (w.text && strcasestr_ascii(w.text, "CYCLE")) { n->seq.cycle = false; n->seq.has_cycle = true; }
            continue;
        }
        if (ident_is(ps, "CYCLE")) { consume(ps); n->seq.cycle = true; n->seq.has_cycle = true; continue; }
        if (ident_is(ps, "CACHE")) { consume(ps); consume(ps); continue; }
        if (ident_is(ps, "ORDER") || peek(ps).type == TOK_ORDER || ident_is(ps, "NOORDER")) { consume(ps); continue; }
        if (ident_is(ps, "OWNED")) { consume(ps); match(ps, TOK_BY); consume(ps); if (match(ps, TOK_DOT)) consume(ps); continue; }
        if (ident_is(ps, "RESTART")) {
            consume(ps);
            n->seq.restart = true;
            if (ident_is(ps, "WITH") || peek(ps).type == TOK_INTEGER || peek(ps).type == TOK_MINUS) {
                if (ident_is(ps, "WITH")) consume(ps);
                SEQ_NUM(n->seq.restart_with);
                n->seq.has_restart_with = true;
            }
            continue;
        }
        #undef SEQ_NUM
        parse_fail(ps, "Unexpected sequence option", peek(ps));
        return;
    }
}

static void parse_sequence(ParserState* ps, ASTNode* n, int op) {
    n->type = NODE_SEQUENCE;
    n->seq.op = op;
    if (ident_is(ps, "IF")) {
        consume(ps);
        if (op == 0) match(ps, TOK_NOT);
        if (!match(ps, TOK_EXISTS)) { parse_fail(ps, "Expected IF [NOT] EXISTS", peek(ps)); return; }
        n->if_exists = true;
    }
    Token nm = consume(ps);
    if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the sequence name", nm); return; }
    if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); nm = consume(ps); }
    copy_text(ps, n->seq.name, sizeof(n->seq.name), nm.text);
    if (op != 1) parse_seq_options(ps, n);
}

// CALL nome(argomenti)
static void parse_call_stmt(ParserState* ps, ASTNode* n) {
    consume(ps);
    n->type = NODE_CALL;
    Token nm = consume(ps);
    if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the procedure name after CALL", nm); return; }
    copy_text(ps, n->call.name, sizeof(n->call.name), nm.text);
    if (!match(ps, TOK_LPAREN)) return;                   // CALL p senza parentesi
    if (match(ps, TOK_RPAREN)) return;
    do {
        if (n->call.nargs >= SV_MAX_ROUTINE_PARAMS) {
            char m[60]; snprintf(m, sizeof(m), "Too many arguments (max %d)", SV_MAX_ROUTINE_PARAMS);
            parse_fail(ps, m, peek(ps)); return;
        }
        if (!n->call.cap_args) {
            n->call.args = sv_calloc(8, sizeof(ASTExpr*));
            if (!n->call.args) { parse_fail(ps, "Out of memory", peek(ps)); return; }
            n->call.cap_args = 8;
        } else if (!args_room(&n->call.args, n->call.nargs, &n->call.cap_args)) { parse_fail(ps, "Out of memory", peek(ps)); return; }
        ASTExpr* e = parse_expr(ps);
        if (!e) return;
        n->call.args[n->call.nargs++] = e;
    } while (match(ps, TOK_COMMA));
    expect(ps, TOK_RPAREN);
}

// CREATE TRIGGER nome {BEFORE | AFTER} {INSERT | UPDATE [OF colonne] | DELETE} ON tabella resto
static ASTNode* parse_create_trigger(ParserState* ps, ASTNode* n) {
    n->type = NODE_CREATE_TRIGGER;
    Token tg = consume(ps);
    if (tg.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the trigger name", tg); return n; }
    copy_text(ps, n->create_trigger.name, sizeof(n->create_trigger.name), tg.text);
    if (match(ps, TOK_BEFORE)) n->create_trigger.before = true;
    else if (match(ps, TOK_AFTER)) n->create_trigger.before = false;
    else { parse_fail(ps, "Expected BEFORE or AFTER", peek(ps)); return n; }
    Token ev = consume(ps);
    if (ev.type != TOK_INSERT && ev.type != TOK_UPDATE && ev.type != TOK_DELETE) { parse_fail(ps, "Expected INSERT, UPDATE or DELETE", ev); return n; }
    copy_text(ps, n->create_trigger.event, sizeof(n->create_trigger.event), ev.type == TOK_INSERT ? "INSERT" : ev.type == TOK_UPDATE ? "UPDATE" : "DELETE");
    int of_start = ps->pos;
    if (ident_is(ps, "OF")) {                            // UPDATE OF colonne: le colonne vanno nel testo salvato
        if (ev.type != TOK_UPDATE) { parse_fail(ps, "OF columns is only allowed with UPDATE", peek(ps)); return n; }
        consume(ps);
        do { consume(ps); } while (match(ps, TOK_COMMA));
    }
    int of_end = ps->pos;
    if (!expect(ps, TOK_ON)) return n;
    Token tbl = table_tok(ps);
    if (tbl.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the table name after ON", tbl); return n; }
    copy_text(ps, n->create_trigger.table_name, sizeof(n->create_trigger.table_name), tbl.text);
    // il resto viene controllato ora e salvato come testo (OF ... + FOR EACH ... + corpo)
    int start = ps->pos;
    TrigProgram* prog = sv_calloc(1, sizeof(TrigProgram));
    if (!prog) { parse_fail(ps, "Out of memory", peek(ps)); return n; }
    QualSave qs;
    qual_save(ps, &qs);
    parse_trigger_rest(ps, prog);
    qual_restore(ps, &qs);
    trig_program_free(prog);
    if (!ps->result->success) return n;
    int end = ps->pos;
    char* text = sv_malloc(SV_MAX_SQL_LEN);
    if (!text) { parse_fail(ps, "Out of memory", peek(ps)); return n; }
    size_t len = 0;
    text[0] = '\0';
    if (of_end > of_start && !tokens_text(ps, of_start, of_end, text, SV_MAX_SQL_LEN - 1)) { free(text); parse_fail(ps, "Trigger is too long", peek(ps)); return n; }
    len = strlen(text);
    if (len) text[len++] = ' ';
    if (!tokens_text(ps, start, end, text + len, SV_MAX_SQL_LEN - len)) { free(text); parse_fail(ps, "Trigger is too long", peek(ps)); return n; }
    n->create_trigger.body = sv_strdup(text);
    free(text);
    if (!n->create_trigger.body) parse_fail(ps, "Out of memory", peek(ps));
    return n;
}

// ═════════════════════════════════════════════════════════════════
//  CREATE TABLE con vincoli
//    CREATE TABLE t ( elemento {, elemento} )
//    elemento := colonna tipo [(n [, m])] { NOT NULL | NULL | PRIMARY KEY | UNIQUE | AUTO_INCREMENT
//                  | DEFAULT valore | [CONSTRAINT nome] CHECK (condizione)
//                  | [CONSTRAINT nome] REFERENCES t2 [(colonna)] [azioni] }
//              | [CONSTRAINT nome] PRIMARY KEY (colonne) | UNIQUE (colonne)
//              | FOREIGN KEY (colonne) REFERENCES t2 [(colonne)] [azioni] | CHECK (condizione)
//    azioni   := { ON DELETE | ON UPDATE  CASCADE | SET NULL | SET DEFAULT | RESTRICT | NO ACTION }
// ═════════════════════════════════════════════════════════════════

// testo SQL dei token [from, to): le stringhe tornano fra apici (con '' raddoppiati)
// un nome che, scritto senza virgolette, non tornerebbe lo stesso identificatore (spazi, simboli,
// cifra iniziale, parola riservata): nel testo ricostruito va tra backtick (`zip code`, `order`)
static bool ident_needs_quotes(const char* t) {
    if (!t || !t[0] || isdigit((unsigned char)t[0])) return true;
    for (const char* q = t; *q; q++)
        if (!isalnum((unsigned char)*q) && *q != '_' && *q != '$' && (unsigned char)*q < 0x80) return true;
    TokenList* tl = lexer_tokenize(t);
    bool plain = tl && tl->count >= 1 && tl->tokens[0].type == TOK_IDENTIFIER && (tl->count == 1 || tl->tokens[1].type == TOK_EOF);
    if (tl) lexer_free(tl);
    return !plain;
}

static bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap) {
    size_t di = 0;
    out[0] = '\0';
    for (int i = from; i < to; i++) {
        const Token* t = &ps->tokens->tokens[i];
        char piece[1100];
        if (t->type == TOK_STRING) {
            size_t k = 0;
            piece[k++] = '\'';
            for (const char* q = t->text; *q && k < sizeof(piece) - 3; q++) {
                if (*q == '\'' || *q == '\\') piece[k++] = *q;
                piece[k++] = *q;
            }
            piece[k++] = '\'';
            piece[k] = '\0';
        } else if (t->type == TOK_IDENTIFIER && ident_needs_quotes(t->text) && !strchr(t->text, '`')) {
            snprintf(piece, sizeof(piece), "`%s`", t->text);
        } else {
            sv_strlcpy(piece, sizeof(piece), t->text);
        }
        size_t pl = strlen(piece);
        bool tight = t->type == TOK_DOT || t->type == TOK_RPAREN || t->type == TOK_COMMA || t->type == TOK_SEMICOLON ||
                     (i > from && (ps->tokens->tokens[i - 1].type == TOK_DOT || ps->tokens->tokens[i - 1].type == TOK_LPAREN)) ||
                     (i > from && t->type == TOK_LPAREN && (ps->tokens->tokens[i - 1].type == TOK_IDENTIFIER ||
                                                             ps->tokens->tokens[i - 1].type == TOK_LEFT || ps->tokens->tokens[i - 1].type == TOK_RIGHT ||
                                                             ps->tokens->tokens[i - 1].type == TOK_INSERT || ps->tokens->tokens[i - 1].type == TOK_TRUNCATE));   // f(x)
        if (di + pl + 2 >= cap) return false;
        if (di > 0 && !tight) out[di++] = ' ';
        memcpy(out + di, piece, pl);
        di += pl;
        out[di] = '\0';
    }
    return true;
}

// '(' nome {, nome} ')'
static int parse_name_list(ParserState* ps, char names[][64], int max) {
    int n = 0;
    if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' before the column list", peek(ps)); return 0; }
    do {
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return n; }
        if (n >= max) { char m[60]; snprintf(m, sizeof(m), "Too many columns in the key (max %d)", max); parse_fail(ps, m, c); return n; }
        copy_text(ps, names[n++], 64, c.text);
        // MySQL: prefisso dell'indice col(191) e direzione
        if (peek(ps).type == TOK_LPAREN && next_is(ps, 1, TOK_INTEGER) && next_is(ps, 2, TOK_RPAREN)) { consume(ps); consume(ps); consume(ps); }
        if (peek(ps).type == TOK_ASC || peek(ps).type == TOK_DESC) consume(ps);
    } while (match(ps, TOK_COMMA));
    if (!match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the column list", peek(ps));
    return n;
}

static int parse_fk_action(ParserState* ps) {
    if (ident_is(ps, "CASCADE"))  { consume(ps); return FK_CASCADE; }
    if (ident_is(ps, "RESTRICT")) { consume(ps); return FK_RESTRICT; }
    if (ident_is(ps, "NO"))       { consume(ps); if (ident_is(ps, "ACTION")) consume(ps); else parse_fail(ps, "Expected ACTION after NO", peek(ps)); return FK_NO_ACTION; }
    if (match(ps, TOK_SET)) {
        if (match(ps, TOK_NULL)) return FK_SET_NULL;
        if (ident_is(ps, "DEFAULT")) { consume(ps); return FK_SET_DEFAULT; }
        parse_fail(ps, "Expected NULL or DEFAULT after SET", peek(ps));
        return FK_NO_ACTION;
    }
    parse_fail(ps, "Expected CASCADE, SET NULL, SET DEFAULT, RESTRICT or NO ACTION", peek(ps));
    return FK_NO_ACTION;
}

// REFERENCES t [(colonne)] [ON DELETE azione] [ON UPDATE azione]   (REFERENCES già consumato)
static void parse_references(ParserState* ps, ConstraintDef* c) {
    Token t = consume(ps);
    if (t.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after REFERENCES", t); return; }
    // REFERENCES db.tabella (dump di MySQL Workbench): il database è quello della tabella creata
    if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); t = consume(ps); }
    copy_text(ps, c->ref_table, sizeof(c->ref_table), t.text);
    if (peek(ps).type == TOK_LPAREN) c->nref = parse_name_list(ps, c->ref_cols, SV_MAX_KEY_COLS);
    while (ps->result->success && peek(ps).type == TOK_ON) {
        consume(ps);
        if (match(ps, TOK_DELETE))      c->on_delete = parse_fk_action(ps);
        else if (match(ps, TOK_UPDATE)) c->on_update = parse_fk_action(ps);
        else { parse_fail(ps, "Expected DELETE or UPDATE after ON", peek(ps)); return; }
    }
}

// CHECK '(' condizione ')'   (CHECK già consumato): salva il testo della condizione
static void parse_check(ParserState* ps, ConstraintDef* c) {
    if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' after CHECK", peek(ps)); return; }
    int start = ps->pos;
    ASTExpr* e = parse_expr(ps);
    int end = ps->pos;
    ast_expr_free(e);
    if (!ps->result->success) return;
    if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the CHECK condition", peek(ps)); return; }
    if (!tokens_text(ps, start, end, c->check, sizeof(c->check)))
        parse_fail(ps, "CHECK condition is too long (max 511 characters)", peek(ps));
}

ConstraintDef* ast_cons_add(ASTNode* n) {
    if (n->create_table.num_cons >= SV_MAX_CONS_DEFS) return NULL;
    if (n->create_table.num_cons == n->create_table.cap_cons) {
        int nc = n->create_table.cap_cons ? n->create_table.cap_cons * 2 : 4;
        ConstraintDef* g = sv_realloc(n->create_table.cons, sizeof(ConstraintDef) * (size_t)nc);
        if (!g) return NULL;
        n->create_table.cons = g;
        n->create_table.cap_cons = nc;
    }
    ConstraintDef* c = &n->create_table.cons[n->create_table.num_cons++];
    memset(c, 0, sizeof(*c));
    return c;
}

TableKeyDef* ast_key_add(ASTNode* n) {
    if (n->create_table.num_keys >= SV_MAX_KEY_DEFS) return NULL;
    if (n->create_table.num_keys == n->create_table.cap_keys) {
        int nc = n->create_table.cap_keys ? n->create_table.cap_keys * 2 : 4;
        TableKeyDef* g = sv_realloc(n->create_table.keys, sizeof(TableKeyDef) * (size_t)nc);
        if (!g) return NULL;
        n->create_table.keys = g;
        n->create_table.cap_keys = nc;
    }
    TableKeyDef* k = &n->create_table.keys[n->create_table.num_keys++];
    memset(k, 0, sizeof(*k));
    return k;
}

static ConstraintDef* new_cons(ParserState* ps, ASTNode* n) {
    ConstraintDef* c = ast_cons_add(n);
    if (!c) {
        char m[64];
        if (n->create_table.num_cons >= SV_MAX_CONS_DEFS) snprintf(m, sizeof(m), "Too many constraints (max %d)", SV_MAX_CONS_DEFS);
        else snprintf(m, sizeof(m), "Out of memory");
        parse_fail(ps, m, peek(ps));
    }
    return c;
}

// USING BTREE | HASH e altre opzioni d'indice di MySQL (KEY_BLOCK_SIZE = n, COMMENT 'x', VISIBLE)
static void skip_index_using(ParserState* ps) {
    for (;;) {
        if (ident_is(ps, "USING")) { consume(ps); consume(ps); continue; }
        if (ident_is(ps, "KEY_BLOCK_SIZE")) { consume(ps); match(ps, TOK_EQ); consume(ps); continue; }
        if (ident_is(ps, "COMMENT") && next_is(ps, 1, TOK_STRING)) { consume(ps); consume(ps); continue; }
        if (ident_is(ps, "VISIBLE") || ident_is(ps, "INVISIBLE")) { consume(ps); continue; }
        return;
    }
}

// vincolo di tabella (dopo l'eventuale CONSTRAINT nome); false se non è un vincolo
static bool parse_table_constraint(ParserState* ps, ConstraintDef* c) {
    if (ident_is(ps, "PRIMARY")) {
        consume(ps);
        expect(ps, TOK_KEY);
        c->kind = CONS_PRIMARY;
        skip_index_using(ps);
        c->ncols = parse_name_list(ps, c->cols, SV_MAX_KEY_COLS);
        skip_index_using(ps);
    } else if (ident_is(ps, "UNIQUE")) {
        consume(ps);
        if (peek(ps).type == TOK_KEY || peek(ps).type == TOK_INDEX) consume(ps);
        if (peek(ps).type == TOK_IDENTIFIER && !ident_is(ps, "USING")) {           // UNIQUE KEY nome (colonne)
            Token nm = consume(ps);
            if (!c->name[0]) copy_text(ps, c->name, sizeof(c->name), nm.text);
        }
        c->kind = CONS_UNIQUE;
        skip_index_using(ps);
        c->ncols = parse_name_list(ps, c->cols, SV_MAX_KEY_COLS);
        skip_index_using(ps);
    } else if (ident_is(ps, "FOREIGN")) {
        consume(ps);
        expect(ps, TOK_KEY);
        c->kind = CONS_FOREIGN;
        c->ncols = parse_name_list(ps, c->cols, SV_MAX_KEY_COLS);
        if (!ident_is(ps, "REFERENCES")) { parse_fail(ps, "Expected REFERENCES", peek(ps)); return true; }
        consume(ps);
        parse_references(ps, c);
    } else if (ident_is(ps, "CHECK")) {
        consume(ps);
        c->kind = CONS_CHECK;
        parse_check(ps, c);
    } else {
        return false;
    }
    return true;
}

// definizione di colonna: nome tipo [(n [, m])] modificatori (vincoli di colonna in n->create_table.cons)
// tipo di una colonna: nome [(dimensione [, decimali])], anche nei nomi di MySQL (bigint(20) unsigned,
// longtext, enum('a','b'), double precision, ...): cd->type diventa il tipo di SegVault, cd->sqltype
// conserva il tipo come scritto (SHOW COLUMNS, information_schema)
static bool parse_type_spec(ParserState* ps, ColumnDef* cd) {
    Token ct = consume(ps);
    // SET('a','b') di MySQL: "SET" è anche una parola chiave
    if (ct.type != TOK_IDENTIFIER && ct.type != TOK_BOOLEAN && ct.type != TOK_SET) { parse_fail(ps, "Expected a column type", ct); return false; }
    char base[40];
    copy_text(ps, base, sizeof(base), ct.text);
    for (char* q = base; *q; q++) *q = (char)tolower((unsigned char)*q);
    // nomi in due parole
    if (!strcmp(base, "double") && ident_is(ps, "PRECISION")) consume(ps);
    else if ((!strcmp(base, "character") || !strcmp(base, "char")) && ident_is(ps, "VARYING")) { consume(ps); snprintf(base, sizeof(base), "varchar"); }
    else if (!strcmp(base, "national") && (ident_is(ps, "CHAR") || ident_is(ps, "VARCHAR") || ident_is(ps, "CHARACTER"))) {
        Token t2 = consume(ps);
        copy_text(ps, base, sizeof(base), t2.text);
        for (char* q = base; *q; q++) *q = (char)tolower((unsigned char)*q);
        if (ident_is(ps, "VARYING")) { consume(ps); snprintf(base, sizeof(base), "varchar"); }
    } else if (!strcmp(base, "long") && (ident_is(ps, "VARCHAR") || ident_is(ps, "VARBINARY"))) {
        Token t2 = consume(ps);
        sv_strlcpy(base, sizeof(base), !strcasecmp(t2.text, "VARBINARY") ? "mediumblob" : "mediumtext");
    }
    char sql[48];
    sv_strlcpy(sql, sizeof(sql), base);
    bool is_enum = !strcmp(base, "enum"), is_set = !strcmp(base, "set");
    int maxlen = 0;
    if (match(ps, TOK_LPAREN)) {
        if (is_enum || is_set) {                       // enum('a','b'): diventa un CHECK (enum)
            char list[480];
            size_t ll = 0;
            list[0] = '\0';
            do {
                Token v = consume(ps);
                if (v.type != TOK_STRING) { parse_fail(ps, "Expected a quoted value in ENUM / SET", v); return false; }
                size_t vl = v.text ? strlen(v.text) : 0;
                if ((int)vl > maxlen) maxlen = (int)vl;
                if (ll + vl * 2 + 6 < sizeof(list)) {
                    { char sep = ll ? ',' : '('; list[ll++] = sep; }
                    list[ll++] = '\'';
                    for (const char* q = v.text; q && *q; q++) { if (*q == '\'') list[ll++] = '\''; list[ll++] = *q; }
                    list[ll++] = '\'';
                    list[ll] = '\0';
                }
            } while (match(ps, TOK_COMMA));
            if (!expect(ps, TOK_RPAREN)) return false;
            list[ll++] = ')';
            list[ll] = '\0';
            snprintf(sql, sizeof(sql), "%s%.*s", base, (int)(sizeof(sql) - strlen(base) - 1), list);
            if (is_enum) snprintf(cd->comment, sizeof(cd->comment), "\x01%s", list);   // segnaposto: diventa un CHECK
        } else {
            Token sz = consume(ps);
            if (sz.type != TOK_INTEGER) { parse_fail(ps, "Expected a size", sz); return false; }
            errno = 0;
            unsigned long long szv = strtoull(sz.text, NULL, 10);
            if (errno == ERANGE || szv > (unsigned long long)INT32_MAX) {   // prima atoi: VARCHAR(4294967297) = varchar(1)
                parse_fail(ps, "Column length too big", sz);
                return false;
            }
            cd->size = (int)szv;
            if (match(ps, TOK_COMMA)) {                    // DECIMAL(p, s)
                Token sc = consume(ps);
                if (sc.type != TOK_INTEGER) { parse_fail(ps, "Expected the number of decimal digits", sc); return false; }
                errno = 0;
                unsigned long long scv = strtoull(sc.text, NULL, 10);
                cd->scale = errno == ERANGE || scv > 1000 ? 1000 : (int)scv;   // fuori scala: rifiutata sotto (> 30)
                cd->has_scale = true;
                if (cd->scale > 30 || cd->scale < 0) { parse_fail(ps, "Too big scale specified (the maximum is 30, as in MySQL)", sc); return false; }
                if (cd->scale > cd->size && cd->size > 0) { parse_fail(ps, "The scale cannot be larger than the precision", sc); return false; }
                snprintf(sql + strlen(sql), sizeof(sql) - strlen(sql), "(%d,%d)", cd->size, cd->scale);
            } else snprintf(sql + strlen(sql), sizeof(sql) - strlen(sql), "(%d)", cd->size);
            if (!expect(ps, TOK_RPAREN)) return false;
        }
    }
    // attributi del tipo
    for (;;) {
        if (ident_is(ps, "UNSIGNED")) { consume(ps); cd->flags |= COLF_UNSIGNED; continue; }
        if (ident_is(ps, "SIGNED") || ident_is(ps, "ZEROFILL")) { consume(ps); continue; }
        if (ident_is(ps, "BINARY") || ident_is(ps, "ASCII") || ident_is(ps, "UNICODE")) { consume(ps); continue; }
        if (ident_is(ps, "SRID") && next_is(ps, 1, TOK_INTEGER)) { consume(ps); consume(ps); continue; }   // GEOMETRY SRID 0
        break;
    }
    if (cd->flags & COLF_UNSIGNED) snprintf(sql + strlen(sql), sizeof(sql) - strlen(sql), " unsigned");
    sv_strlcpy(cd->sqltype, sizeof(cd->sqltype), sql);

    // tipo di SegVault
    static const struct { const char* my; const char* sv; } MAP[] = {
        { "integer", "INT" }, { "int", "INT" }, { "mediumint", "INT" }, { "smallint", "INT" }, { "tinyint", "INT" }, { "int1", "INT" },
        { "int2", "INT" }, { "int3", "INT" }, { "int4", "INT" }, { "middleint", "INT" }, { "year", "INT" },
        { "bigint", "BIGINT" }, { "int8", "BIGINT" }, { "serial", "BIGINT" }, { "bit", "BIGINT" },
        { "float", "FLOAT" }, { "double", "FLOAT" }, { "real", "FLOAT" }, { "float4", "FLOAT" }, { "float8", "FLOAT" },
        { "decimal", "DECIMAL" }, { "numeric", "DECIMAL" }, { "dec", "DECIMAL" }, { "fixed", "DECIMAL" },
        { "char", "CHAR" }, { "character", "CHAR" }, { "nchar", "CHAR" },
        { "varchar", "VARCHAR" }, { "nvarchar", "VARCHAR" }, { "varchar2", "VARCHAR" }, { "time", "VARCHAR" },
        { "text", "TEXT" }, { "tinytext", "TEXT" }, { "mediumtext", "TEXT" }, { "longtext", "TEXT" }, { "json", "TEXT" },
        { "enum", "VARCHAR" }, { "set", "TEXT" }, { "clob", "TEXT" }, { "string", "TEXT" },
        { "blob", "BLOB" }, { "tinyblob", "BLOB" }, { "mediumblob", "BLOB" }, { "longblob", "BLOB" }, { "binary", "BLOB" },
        { "varbinary", "BLOB" }, { "bytea", "BLOB" }, { "geometry", "BLOB" }, { "point", "BLOB" }, { "linestring", "BLOB" },
        { "polygon", "BLOB" }, { "multipoint", "BLOB" }, { "multilinestring", "BLOB" }, { "multipolygon", "BLOB" },
        { "geometrycollection", "BLOB" }, { "geomcollection", "BLOB" },
        { "bool", "BOOL" }, { "boolean", "BOOL" },
        { "date", "DATE" }, { "datetime", "DATETIME" }, { "timestamp", "DATETIME" },
    };
    const char* sv = NULL;
    for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]) && !sv; i++) if (!strcmp(base, MAP[i].my)) sv = MAP[i].sv;
    if (!sv) { copy_text(ps, cd->type, sizeof(cd->type), ct.text); cd->sqltype[0] = '\0'; return true; }   // l'executor dirà "Unknown type"
    sv_strlcpy(cd->type, sizeof(cd->type), sv);
    // un INT UNSIGNED arriva a 4294967295: serve un BIGINT
    if (!strcmp(sv, "INT") && (cd->flags & COLF_UNSIGNED) && (!strcmp(base, "int") || !strcmp(base, "integer") || !strcmp(base, "mediumint")))
        snprintf(cd->type, sizeof(cd->type), "BIGINT");
    if (!strcmp(base, "time")) cd->size = 20;
    if (is_enum) cd->size = maxlen > 0 ? maxlen : 1;
    if (!strcmp(sv, "INT") || !strcmp(sv, "BIGINT") || !strcmp(sv, "FLOAT") || !strcmp(sv, "TEXT") || !strcmp(sv, "BLOB") ||
        !strcmp(sv, "DATE") || !strcmp(sv, "DATETIME") || !strcmp(sv, "BOOL")) cd->size = 0;   // (n) di MySQL = larghezza di visualizzazione
    if (!strcmp(base, "serial")) { cd->auto_increment = true; cd->nullable = false; cd->flags |= COLF_UNSIGNED; }
    // il tipo scritto serve solo se dice più del tipo di SegVault
    if (!strcasecmp(cd->sqltype, cd->type)) cd->sqltype[0] = '\0';
    return true;
}

// valore dopo DEFAULT: numero (anche con segno), stringa, NULL o parola
static bool parse_default_value(ParserState* ps, char* out, size_t n) {
    Token dv = consume(ps);
    if (dv.type == TOK_MINUS || dv.type == TOK_PLUS) {          // DEFAULT -1
        Token num = consume(ps);
        if (num.type != TOK_INTEGER && num.type != TOK_FLOAT) { parse_fail(ps, "Expected a number after the sign", num); return false; }
        snprintf(out, n, "%s%.100s", dv.type == TOK_MINUS ? "-" : "", num.text);
        return true;
    }
    if (dv.type == TOK_IDENTIFIER && peek(ps).type == TOK_LPAREN) {        // CURRENT_TIMESTAMP(6), NOW()
        copy_text(ps, out, n, dv.text);
        consume(ps);
        while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps);
        expect(ps, TOK_RPAREN);
        return true;
    }
    if (dv.type == TOK_LPAREN) {                                           // DEFAULT (espressione): il testo
        int start = ps->pos, depth = 1;
        while (depth > 0 && peek(ps).type != TOK_EOF) {
            Token t = consume(ps);
            if (t.type == TOK_LPAREN) depth++;
            else if (t.type == TOK_RPAREN) depth--;
        }
        if (!tokens_text(ps, start, ps->pos - 1, out, n)) { parse_fail(ps, "DEFAULT expression is too long", dv); return false; }
        size_t l = strlen(out);                                            // valore fra apici: senza apici
        if (l >= 2 && out[0] == '\'' && out[l - 1] == '\'') { memmove(out, out + 1, l - 2); out[l - 2] = '\0'; }
        return true;
    }
    if (dv.type == TOK_INTEGER || dv.type == TOK_FLOAT || dv.type == TOK_STRING || dv.type == TOK_NULL || dv.type == TOK_IDENTIFIER ||
        dv.type == TOK_BOOLEAN) {
        copy_text(ps, out, n, dv.text);
        return true;
    }
    parse_fail(ps, "Expected a value after DEFAULT", dv);
    return false;
}

// (espressione) [STORED | VIRTUAL | PERSISTENT] di una colonna calcolata: il testo in comment
static bool parse_gen_column(ParserState* ps, ColumnDef* cd) {
    consume(ps);                                          // '('
    int st = ps->pos;
    ASTExpr* e = parse_expr(ps);
    if (!e) return false;
    ast_expr_free(e);
    int en = ps->pos;
    if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the expression of the generated column", peek(ps)); return false; }
    if (!tokens_text(ps, st, en, cd->comment, sizeof(cd->comment))) { parse_fail(ps, "Generated column expression is too long (max 255 characters)", peek(ps)); return false; }
    cd->flags |= COLF_GENERATED;
    if (ident_is(ps, "STORED") || ident_is(ps, "VIRTUAL") || ident_is(ps, "PERSISTENT")) consume(ps);
    return true;
}

static void parse_column_def(ParserState* ps, ASTNode* n) {
    ColumnDef* cd = ast_create_new_col(n);
    if (!cd) { parse_fail(ps, "Too many columns (max 1024)", peek(ps)); return; }
    cd->nullable = true;                       // come in SQL standard: NULL ammesso se non dichiarato
    Token cn = consume(ps);
    if (cn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", cn); return; }
    copy_text(ps, cd->name, sizeof(cd->name), cn.text);
    if (!parse_type_spec(ps, cd)) return;
    n->create_table.num_columns++;
    for (;;) {
        if (!ps->result->success) return;
        char ccn[64] = "";
        if (ident_is(ps, "CONSTRAINT")) {
            consume(ps);
            Token nm = consume(ps);
            if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a name after CONSTRAINT", nm); return; }
            copy_text(ps, ccn, sizeof(ccn), nm.text);
            if (!ident_is(ps, "CHECK") && !ident_is(ps, "REFERENCES") && !ident_is(ps, "UNIQUE") && !ident_is(ps, "PRIMARY")) {
                parse_fail(ps, "Expected CHECK, REFERENCES, UNIQUE or PRIMARY KEY after the constraint name", peek(ps));
                return;
            }
        }
        if (match(ps, TOK_NOT)) {
            if (!match(ps, TOK_NULL)) { parse_fail(ps, "Expected NULL after NOT", peek(ps)); return; }
            cd->nullable = false;
        } else if (match(ps, TOK_NULL)) {
            cd->nullable = true;
        } else if (ident_is(ps, "PRIMARY")) {
            consume(ps);
            expect(ps, TOK_KEY);
            cd->primary_key = true;
            cd->nullable = false;
            if (ccn[0]) {
                ConstraintDef* c = new_cons(ps, n);
                if (!c) return;
                memcpy(c->name, ccn, sizeof(c->name));
                c->kind = CONS_PRIMARY; c->ncols = 1;
                memcpy(c->cols[0], cd->name, 64);
            }
        } else if (ident_is(ps, "UNIQUE")) {
            consume(ps);
            if (peek(ps).type == TOK_KEY) consume(ps);               // UNIQUE KEY
            ConstraintDef* c = new_cons(ps, n);
            if (!c) return;
            memcpy(c->name, ccn, sizeof(c->name));
            c->kind = CONS_UNIQUE; c->ncols = 1;
            memcpy(c->cols[0], cd->name, 64);
        } else if (ident_is(ps, "AUTO_INCREMENT") || ident_is(ps, "AUTOINCREMENT")) {
            consume(ps);
            cd->auto_increment = true;
        } else if (ident_is(ps, "GENERATED") && (peek2_ident(ps, "ALWAYS") || next_is(ps, 1, TOK_BY))) {
            // GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY [(START WITH n INCREMENT BY k)] (standard): AUTO_INCREMENT
            consume(ps);
            if (ident_is(ps, "ALWAYS")) consume(ps);
            else { consume(ps); if (ident_is(ps, "DEFAULT")) consume(ps); }
            if (!match(ps, TOK_AS)) { parse_fail(ps, "Expected AS IDENTITY or AS (expression)", peek(ps)); return; }
            if (peek(ps).type == TOK_LPAREN) {               // GENERATED ALWAYS AS (espressione) [STORED | VIRTUAL]
                if (!parse_gen_column(ps, cd)) return;
                continue;
            }
            if (!ident_is(ps, "IDENTITY")) { parse_fail(ps, "Expected AS IDENTITY or AS (expression)", peek(ps)); return; }
            consume(ps);
            if (match(ps, TOK_LPAREN)) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); match(ps, TOK_RPAREN); }
            cd->auto_increment = true;
        } else if (peek(ps).type == TOK_AS && next_is(ps, 1, TOK_LPAREN)) {   // MySQL: col tipo AS (espressione) [STORED]
            consume(ps);
            if (!parse_gen_column(ps, cd)) return;
        } else if (ident_is(ps, "IDENTITY")) {                        // SQL Server: IDENTITY [(1, 1)]
            consume(ps);
            if (match(ps, TOK_LPAREN)) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); match(ps, TOK_RPAREN); }
            cd->auto_increment = true;
        } else if (ident_is(ps, "COMMENT")) {                         // MySQL: COMMENT 'testo'
            consume(ps);
            Token cm = consume(ps);
            if (cm.type != TOK_STRING) { parse_fail(ps, "Expected a quoted comment", cm); return; }
            if (cd->comment[0] != '\x01' && !(cd->flags & COLF_GENERATED)) copy_text(ps, cd->comment, sizeof(cd->comment), cm.text);
        } else if (ident_is(ps, "COLLATE") || ident_is(ps, "CHARSET") || ident_is(ps, "CHARACTER")) {
            bool cs = ident_is(ps, "CHARACTER");
            bool coll = ident_is(ps, "COLLATE");
            consume(ps);
            if (cs && ident_is(ps, "SET")) consume(ps);
            else if (cs && peek(ps).type == TOK_SET) consume(ps);
            match(ps, TOK_EQ);
            Token cv = consume(ps);
            if (coll && (cv.type == TOK_IDENTIFIER || cv.type == TOK_STRING)) {   // collation della colonna (prima ignorata)
                size_t l = strlen(cv.text);
                cd->flags &= (uint8_t)~(COLF_CI | COLF_BIN);
                cd->flags |= l > 3 && !strcasecmp(cv.text + l - 3, "_ci") ? COLF_CI : COLF_BIN;
            }
        } else if (ident_is(ps, "UNSIGNED") || ident_is(ps, "SIGNED") || ident_is(ps, "ZEROFILL") ||
                   ident_is(ps, "VISIBLE") || ident_is(ps, "INVISIBLE")) {
            if (ident_is(ps, "UNSIGNED")) cd->flags |= COLF_UNSIGNED;
            consume(ps);
        } else if (ident_is(ps, "COLUMN_FORMAT") || ident_is(ps, "STORAGE")) {
            consume(ps);
            consume(ps);
        } else if (match(ps, TOK_ON)) {                               // ON UPDATE CURRENT_TIMESTAMP[(n)]
            if (!match(ps, TOK_UPDATE)) { parse_fail(ps, "Expected UPDATE after ON", peek(ps)); return; }
            Token f = consume(ps);
            if (f.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected CURRENT_TIMESTAMP after ON UPDATE", f); return; }
            if (match(ps, TOK_LPAREN)) { while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps); expect(ps, TOK_RPAREN); }
            cd->flags |= COLF_ON_UPDATE_NOW;
        } else if (peek(ps).type == TOK_KEY) {                       // MySQL: "col INT KEY" = PRIMARY KEY
            consume(ps);
            cd->primary_key = true;
            cd->nullable = false;
        } else if (ident_is(ps, "DEFAULT")) {
            consume(ps);
            if (!parse_default_value(ps, cd->default_val, sizeof(cd->default_val))) return;
            cd->has_default = true;
        } else if (ident_is(ps, "CHECK")) {
            consume(ps);
            ConstraintDef* c = new_cons(ps, n);
            if (!c) return;
            memcpy(c->name, ccn, sizeof(c->name));
            c->kind = CONS_CHECK;
            parse_check(ps, c);
        } else if (ident_is(ps, "REFERENCES")) {
            consume(ps);
            ConstraintDef* c = new_cons(ps, n);
            if (!c) return;
            memcpy(c->name, ccn, sizeof(c->name));
            c->kind = CONS_FOREIGN; c->ncols = 1;
            memcpy(c->cols[0], cd->name, 64);
            parse_references(ps, c);
        } else {
            break;
        }
    }
}

static void parse_create_table(ParserState* ps, ASTNode* n) {
    n->type = NODE_CREATE_TABLE;
    Token tn = table_tok(ps);
    if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after CREATE TABLE", tn); return; }
    copy_text(ps, n->create_table.table_name, sizeof(n->create_table.table_name), tn.text);
    if (match(ps, TOK_LIKE)) {                                   // CREATE TABLE t LIKE s: stessa struttura, vuota
        Token src = table_tok(ps);
        if (src.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after LIKE", src); return; }
        copy_text(ps, n->create_table.like_table, sizeof(n->create_table.like_table), src.text);
        return;
    }
    if (peek(ps).type == TOK_AS || query_starts(ps, 0)) {        // CREATE TABLE t [AS] SELECT ...: colonne e righe del risultato
        match(ps, TOK_AS);
        if (!query_starts(ps, 0)) { parse_fail(ps, "Expected SELECT after AS", peek(ps)); return; }
        n->create_table.as_select = parse_query(ps);
        return;
    }
    if (!expect(ps, TOK_LPAREN)) return;
    do {
        if (!ps->result->success) return;
        // vincolo di tabella
        char cname[64] = "";
        bool named = false;
        if (ident_is(ps, "CONSTRAINT")) {
            consume(ps);
            Token nm = consume(ps);
            if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a name after CONSTRAINT", nm); return; }
            copy_text(ps, cname, sizeof(cname), nm.text);
            named = true;
        }
        if (named || ident_is(ps, "PRIMARY") || ident_is(ps, "UNIQUE") || ident_is(ps, "FOREIGN") || ident_is(ps, "CHECK")) {
            ConstraintDef* c = new_cons(ps, n);
            if (!c) return;
            memcpy(c->name, cname, sizeof(c->name));
            if (!parse_table_constraint(ps, c)) { parse_fail(ps, "Expected PRIMARY KEY, UNIQUE, FOREIGN KEY or CHECK", peek(ps)); return; }
            continue;
        }
        // MySQL: KEY | INDEX | FULLTEXT [KEY|INDEX] | SPATIAL [KEY|INDEX] [nome] (colonne)
        bool fulltext = ident_is(ps, "FULLTEXT"), spatial = ident_is(ps, "SPATIAL");
        if (peek(ps).type == TOK_KEY || peek(ps).type == TOK_INDEX || fulltext || spatial) {
            consume(ps);
            if ((fulltext || spatial) && (peek(ps).type == TOK_KEY || peek(ps).type == TOK_INDEX)) consume(ps);
            TableKeyDef* k = ast_key_add(n);
            if (!k) {
                char m[64];
                if (n->create_table.num_keys >= SV_MAX_KEY_DEFS) snprintf(m, sizeof(m), "Too many indexes (max %d)", SV_MAX_KEY_DEFS);
                else snprintf(m, sizeof(m), "Out of memory");
                parse_fail(ps, m, peek(ps));
                return;
            }
            if (peek(ps).type == TOK_IDENTIFIER && !ident_is(ps, "USING")) { Token nm = consume(ps); copy_text(ps, k->name, sizeof(k->name), nm.text); }
            skip_index_using(ps);
            k->ncols = parse_name_list(ps, k->cols, SV_MAX_KEY_COLS);
            skip_index_using(ps);
            k->fulltext = fulltext;
            if (!ps->result->success) return;
            if (spatial) n->create_table.num_keys--;              // SPATIAL: ignorato
            continue;
        }
        parse_column_def(ps, n);
        if (!ps->result->success) return;
    } while (match(ps, TOK_COMMA));
    if (!expect(ps, TOK_RPAREN)) return;
    // opzioni di tabella di MySQL: ENGINE = x, [DEFAULT] CHARSET = x, COLLATE x, AUTO_INCREMENT = n, COMMENT = '...'
    while (ps->result->success && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
        if (match(ps, TOK_COMMA)) continue;
        if (ident_is(ps, "DEFAULT")) { consume(ps); continue; }
        Token o = consume(ps);
        if (o.type != TOK_IDENTIFIER && o.type != TOK_SET) { parse_fail(ps, "Unexpected text after the column list", o); return; }
        char opt[40];
        copy_text(ps, opt, sizeof(opt), o.text);
        if (!strcasecmp(opt, "CHARACTER") && (ident_is(ps, "SET") || peek(ps).type == TOK_SET)) { consume(ps); snprintf(opt, sizeof(opt), "CHARSET"); }
        if (!strcasecmp(opt, "PARTITION")) { parse_fail(ps, "PARTITION BY is not supported", o); return; }
        match(ps, TOK_EQ);
        Token v = consume(ps);
        if (v.type == TOK_EOF || v.type == TOK_SEMICOLON) { parse_fail(ps, "Expected a value for the table option", v); return; }
        if (!strcasecmp(opt, "COMMENT")) copy_text(ps, n->create_table.comment, sizeof(n->create_table.comment), v.text);
        else if (!strcasecmp(opt, "COLLATE")) copy_text(ps, n->create_table.collation, sizeof(n->create_table.collation), v.text);
        else if (!strcasecmp(opt, "CHARSET") && !n->create_table.collation[0] && v.text) {
            if (!strncasecmp(v.text, "utf8mb4", 7)) snprintf(n->create_table.collation, sizeof(n->create_table.collation), "utf8mb4_general_ci");
            else if (!strncasecmp(v.text, "utf8", 4)) snprintf(n->create_table.collation, sizeof(n->create_table.collation), "utf8mb3_general_ci");
            else if (!strncasecmp(v.text, "latin1", 6)) snprintf(n->create_table.collation, sizeof(n->create_table.collation), "latin1_swedish_ci");
        } else if (!strcasecmp(opt, "AUTO_INCREMENT") && v.text) n->create_table.auto_increment = atoll(v.text);
        // ENGINE, ROW_FORMAT, STATS_*, KEY_BLOCK_SIZE, ...: accettate e ignorate
    }
}

static bool view_option(Token t) {
    return t.type == TOK_IDENTIFIER && t.text &&
           (!strcasecmp(t.text, "ALGORITHM") || !strcasecmp(t.text, "DEFINER") || !strcasecmp(t.text, "SQL"));
}

// nome [(colonne)] AS SELECT ... [WITH [CASCADED | LOCAL] CHECK OPTION]   (dopo CREATE VIEW / ALTER VIEW)
// La definizione è ricostruita dai token (le stringhe tornano fra apici); con le colonne diventa
// WITH nome (colonne) AS (SELECT ...) SELECT * FROM nome
static void parse_view_def(ParserState* ps, ASTNode* n) {
    n->type = NODE_CREATE_VIEW;
    Token vn = consume(ps);
    if (vn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the view name", vn); return; }
    copy_text(ps, n->create_view.view_name, sizeof(n->create_view.view_name), vn.text);
    int cols_from = -1, cols_to = -1;
    if (peek(ps).type == TOK_LPAREN) {
        cols_from = ps->pos;
        consume(ps);
        do {
            Token c = consume(ps);
            if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in the view column list", c); return; }
        } while (match(ps, TOK_COMMA));
        if (!expect(ps, TOK_RPAREN)) return;
        cols_to = ps->pos;
    }
    if (!expect(ps, TOK_AS)) return;
    if (!query_starts(ps, 0)) { parse_fail(ps, "A view must be defined by a SELECT", peek(ps)); return; }
    int start = ps->pos;
    ASTNode* probe = parse_query(ps);                    // la definizione deve essere una SELECT valida
    free_node(probe);
    if (!ps->result->success) return;
    int end = ps->pos;
    if (ident_is(ps, "WITH")) {                           // WITH [CASCADED | LOCAL] CHECK OPTION: accettato
        consume(ps);
        if (ident_is(ps, "CASCADED") || ident_is(ps, "LOCAL")) consume(ps);
        if (!ident_is(ps, "CHECK")) { parse_fail(ps, "Expected CHECK OPTION", peek(ps)); return; }
        consume(ps);
        if (!ident_is(ps, "OPTION")) { parse_fail(ps, "Expected CHECK OPTION", peek(ps)); return; }
        consume(ps);
    }
    if (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) { parse_fail(ps, "Unexpected text in the view definition", peek(ps)); return; }
    size_t cap = SV_MAX_SQL_LEN;
    char* def = sv_malloc(cap);
    if (!def) { parse_fail(ps, "Out of memory", peek(ps)); return; }
    def[0] = '\0';
    bool fits;
    if (cols_from >= 0) {
        size_t l = (size_t)snprintf(def, cap, "WITH %s ", n->create_view.view_name);
        fits = l < cap && tokens_text(ps, cols_from, cols_to, def + l, cap - l);
        l = strlen(def);
        if (fits) fits = l + 6 < cap && (strcat(def, " AS ("), tokens_text(ps, start, end, def + l + 5, cap - l - 5));
        l = strlen(def);
        if (fits) fits = (size_t)snprintf(def + l, cap - l, ") SELECT * FROM %s", n->create_view.view_name) < cap - l;
    } else fits = tokens_text(ps, start, end, def, cap);
    if (!fits) parse_fail(ps, "View definition is too long (max 64 KB)", peek(ps));
    else if (!(n->create_view.definition = sv_strdup(def))) parse_fail(ps, "Out of memory", peek(ps));
    free(def);
}

// il token dopo quello corrente è la parola w?
static bool peek2_ident(ParserState* ps, const char* w) {
    if (ps->pos + 1 >= ps->tokens->count) return false;
    const Token* t = &ps->tokens->tokens[ps->pos + 1];
    return t->text && !strcasecmp(t->text, w);
}

// ── SHOW di MySQL ────────────────────────────────────────────────
// SHOW COLUMNS, SHOW INDEX / KEYS, SHOW TABLE STATUS, SHOW DATABASES LIKE, SHOW CREATE DATABASE,
// SHOW ENGINES, ... diventano SELECT su information_schema (stessi nomi di colonna di MySQL).

// letterale SQL fra apici
static void sql_quote(char* out, size_t n, const char* v) {
    size_t o = 0;
    if (o + 1 < n) out[o++] = '\'';
    for (; v && *v && o + 3 < n; v++) {
        if (*v == '\'' || *v == '\\') out[o++] = *v;
        out[o++] = *v;
    }
    if (o + 1 < n) out[o++] = '\'';
    out[o] = '\0';
}

// [FROM | IN] nome [. nome]: table = ultima parte, db = prima (se c'è)
static bool show_target(ParserState* ps, char* db, char* table) {
    db[0] = table[0] = '\0';
    if (!match(ps, TOK_FROM) && !match(ps, TOK_IN)) { parse_fail(ps, "Expected FROM table", peek(ps)); return false; }
    Token a = consume(ps);
    if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", a); return false; }
    copy_text(ps, table, 64, a.text);
    if (match(ps, TOK_DOT)) {
        Token b = consume(ps);
        if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", b); return false; }
        memcpy(db, table, 64);
        copy_text(ps, table, 64, b.text);
    }
    if (match(ps, TOK_FROM) || match(ps, TOK_IN)) {            // SHOW COLUMNS FROM t FROM db
        Token d = consume(ps);
        if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); return false; }
        copy_text(ps, db, 64, d.text);
    }
    return true;
}

// [LIKE 'p' | WHERE condizione] in coda: like = condizione SQL sulla colonna, where = testo
static bool show_filter(ParserState* ps, const char* like_col, char* like, size_t ln, char* where, size_t wn) {
    like[0] = where[0] = '\0';
    if (ident_is(ps, "LIKE") || peek(ps).type == TOK_LIKE) {
        consume(ps);
        Token p = consume(ps);
        if (p.type != TOK_STRING) { parse_fail(ps, "Expected a quoted pattern after LIKE", p); return false; }
        char q[300];
        sql_quote(q, sizeof(q), p.text);
        snprintf(like, ln, " AND %s LIKE %s", like_col, q);
    } else if (match(ps, TOK_WHERE)) {
        int start = ps->pos;
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        if (!tokens_text(ps, start, ps->pos, where, wn)) { parse_fail(ps, "WHERE condition is too long", peek(ps)); return false; }
    }
    return true;
}

static ASTNode* parse_generated(ParserState* ps, const char* sql) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    ASTNode* st = NULL;
    if (pr && pr->success && pr->count == 1) { st = pr->statements[0]; pr->count = 0; }
    else parse_fail(ps, pr && pr->error[0] ? pr->error : "Out of memory", peek(ps));
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    if (st) snprintf(ps->qual_db, sizeof(ps->qual_db), "information_schema");
    return st;
}

// NULL (posizione invariata) se non è uno dei SHOW di MySQL gestiti così
static ASTNode* parse_show_mysql(ParserState* ps) {
    int save = ps->pos;
    bool full = false;
    if (ident_is(ps, "FULL")) { consume(ps); full = true; }
    char db[64] = "", table[64] = "", like[400] = "", where[2048] = "", schema[200] = "", sql[6000] = "", tq[200] = "";
    if (ident_is(ps, "COLUMNS") || ident_is(ps, "FIELDS")) {
        consume(ps);
        if (!show_target(ps, db, table) || !show_filter(ps, "COLUMN_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        sql_quote(tq, sizeof(tq), table);
        snprintf(sql, sizeof(sql),
                 "SELECT COLUMN_NAME AS `Field`, COLUMN_TYPE AS `Type`, %s IS_NULLABLE AS `Null`, COLUMN_KEY AS `Key`, "
                 "COLUMN_DEFAULT AS `Default`, EXTRA AS `Extra`%s FROM information_schema.COLUMNS "
                 "WHERE TABLE_SCHEMA = %s AND TABLE_NAME = %s%s ORDER BY ORDINAL_POSITION",
                 full ? "COLLATION_NAME AS `Collation`," : "", full ? ", PRIVILEGES AS `Privileges`, COLUMN_COMMENT AS `Comment`" : "",
                 schema, tq, like);
    } else if ((peek(ps).type == TOK_INDEX && !full) || ident_is(ps, "KEYS")) {
        consume(ps);
        if (!show_target(ps, db, table) || !show_filter(ps, "INDEX_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        sql_quote(tq, sizeof(tq), table);
        snprintf(sql, sizeof(sql),
                 "SELECT TABLE_NAME AS `Table`, NON_UNIQUE AS `Non_unique`, INDEX_NAME AS `Key_name`, SEQ_IN_INDEX AS `Seq_in_index`, "
                 "COLUMN_NAME AS `Column_name`, COLLATION AS `Collation`, CARDINALITY AS `Cardinality`, SUB_PART AS `Sub_part`, "
                 "PACKED AS `Packed`, NULLABLE AS `Null`, INDEX_TYPE AS `Index_type`, COMMENT AS `Comment`, "
                 "INDEX_COMMENT AS `Index_comment`, IS_VISIBLE AS `Visible`, EXPRESSION AS `Expression` "
                 "FROM information_schema.STATISTICS WHERE TABLE_SCHEMA = %s AND TABLE_NAME = %s%s", schema, tq, like);
    } else if (peek(ps).type == TOK_TABLE && !full) {
        consume(ps);
        if (!ident_is(ps, "STATUS")) { ps->pos = save; return NULL; }
        consume(ps);
        db[0] = '\0';
        if (match(ps, TOK_FROM) || match(ps, TOK_IN)) { Token d = consume(ps); copy_text(ps, db, sizeof(db), d.text); }
        if (!show_filter(ps, "TABLE_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        snprintf(sql, sizeof(sql),
                 "SELECT TABLE_NAME AS `Name`, ENGINE AS `Engine`, VERSION AS `Version`, ROW_FORMAT AS `Row_format`, "
                 "TABLE_ROWS AS `Rows`, AVG_ROW_LENGTH AS `Avg_row_length`, DATA_LENGTH AS `Data_length`, "
                 "MAX_DATA_LENGTH AS `Max_data_length`, INDEX_LENGTH AS `Index_length`, DATA_FREE AS `Data_free`, "
                 "AUTO_INCREMENT AS `Auto_increment`, CREATE_TIME AS `Create_time`, UPDATE_TIME AS `Update_time`, "
                 "CHECK_TIME AS `Check_time`, TABLE_COLLATION AS `Collation`, CHECKSUM AS `Checksum`, "
                 "CREATE_OPTIONS AS `Create_options`, TABLE_COMMENT AS `Comment` FROM information_schema.TABLES "
                 "WHERE TABLE_SCHEMA = %s%s", schema, like);
    } else if (!full && (ident_is(ps, "DATABASES") || ident_is(ps, "SCHEMAS")) &&
               (next_is(ps, 1, TOK_LIKE) || next_is(ps, 1, TOK_WHERE))) {
        consume(ps);
        if (!show_filter(ps, "SCHEMA_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT SCHEMA_NAME AS `Database` FROM information_schema.SCHEMATA WHERE 1 = 1%s ORDER BY SCHEMA_NAME", like);
    } else if (!full && peek(ps).type == TOK_CREATE && (next_is(ps, 1, TOK_DATABASE) || (peek2_ident(ps, "SCHEMA")))) {
        consume(ps);
        consume(ps);
        if (ident_is(ps, "IF")) { consume(ps); match(ps, TOK_NOT); match(ps, TOK_EXISTS); }
        Token d = consume(ps);
        if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); return NULL; }
        copy_text(ps, db, sizeof(db), d.text);
        sql_quote(schema, sizeof(schema), db);
        char create[300], cq[400];
        snprintf(create, sizeof(create), "CREATE DATABASE `%s` /*!40100 DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_general_ci */", db);
        sql_quote(cq, sizeof(cq), create);
        snprintf(sql, sizeof(sql), "SELECT SCHEMA_NAME AS `Database`, %s AS `Create Database` FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = %s", cq, schema);
    } else if (!full && ((ident_is(ps, "MASTER") && peek2_ident(ps, "STATUS")) ||
                         (ident_is(ps, "BINARY") && peek2_ident(ps, "LOG") && next_is(ps, 2, TOK_IDENTIFIER)))) {
        // SHOW MASTER STATUS / SHOW BINARY LOG STATUS (8.4): il log binario non c'è (P4.4), quindi nessuna riga, come
        // un MySQL con il binlog spento (mysqldump --source-data, strumenti di replica)
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        snprintf(sql, sizeof(sql), "SELECT '' AS `File`, 0 AS `Position`, '' AS `Binlog_Do_DB`, '' AS `Binlog_Ignore_DB`, "
                 "'' AS `Executed_Gtid_Set` FROM information_schema.SCHEMATA WHERE 1 = 0");
    } else if (!full && ident_is(ps, "TRIGGERS")) {
        // SHOW TRIGGERS [FROM | IN x] [LIKE 'tabella' | WHERE ...], con le colonne di MySQL (mysqldump chiede
        // SHOW TRIGGERS LIKE 't' per ogni tabella). FROM x: il database x come in MySQL, oppure, come SegVault ha sempre
        // accettato, la tabella x del database corrente
        consume(ps);
        if (match(ps, TOK_FROM) || match(ps, TOK_IN)) {
            Token d = consume(ps);
            if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); return NULL; }
            copy_text(ps, db, sizeof(db), d.text);
        }
        if (!show_filter(ps, "EVENT_OBJECT_TABLE", like, sizeof(like), where, sizeof(where))) return NULL;
        char scope[400];
        if (db[0]) {
            sql_quote(schema, sizeof(schema), db);
            snprintf(scope, sizeof(scope), "(TRIGGER_SCHEMA = %s OR (TRIGGER_SCHEMA = DATABASE() AND EVENT_OBJECT_TABLE = %s))", schema, schema);
        } else snprintf(scope, sizeof(scope), "TRIGGER_SCHEMA = DATABASE()");
        snprintf(sql, sizeof(sql),
                 "SELECT * FROM (SELECT TRIGGER_NAME AS `Trigger`, EVENT_MANIPULATION AS `Event`, EVENT_OBJECT_TABLE AS `Table`, "
                 "ACTION_STATEMENT AS `Statement`, ACTION_TIMING AS `Timing`, CREATED AS `Created`, SQL_MODE AS `sql_mode`, "
                 "DEFINER AS `Definer`, 'utf8mb4' AS `character_set_client`, 'utf8mb4_general_ci' AS `collation_connection`, "
                 "'utf8mb4_general_ci' AS `Database Collation` FROM information_schema.TRIGGERS WHERE %s%s ORDER BY ACTION_ORDER) AS r",
                 scope, like);
        if (where[0]) { size_t l = strlen(sql); snprintf(sql + l, sizeof(sql) - l, " WHERE %s", where); }
    } else if (!full && ident_is(ps, "EVENTS")) {
        // P4.1: SHOW EVENTS [FROM | IN db] [LIKE 'x' | WHERE ...] (mysqldump --events, phpMyAdmin)
        consume(ps);
        if (match(ps, TOK_FROM) || match(ps, TOK_IN)) {
            Token d = consume(ps);
            if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); return NULL; }
            copy_text(ps, db, sizeof(db), d.text);
        }
        if (!show_filter(ps, "EVENT_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        snprintf(sql, sizeof(sql),
                 "SELECT * FROM (SELECT EVENT_SCHEMA AS `Db`, EVENT_NAME AS `Name`, DEFINER AS `Definer`, TIME_ZONE AS `Time zone`, "
                 "EVENT_TYPE AS `Type`, EXECUTE_AT AS `Execute at`, INTERVAL_VALUE AS `Interval value`, INTERVAL_FIELD AS `Interval field`, "
                 "STARTS AS `Starts`, ENDS AS `Ends`, STATUS AS `Status`, ORIGINATOR AS `Originator`, "
                 "CHARACTER_SET_CLIENT AS `character_set_client`, COLLATION_CONNECTION AS `collation_connection`, "
                 "DATABASE_COLLATION AS `Database Collation` FROM information_schema.EVENTS WHERE EVENT_SCHEMA = %s%s ORDER BY EVENT_NAME) AS r",
                 schema, like);
        if (where[0]) { size_t l = strlen(sql); snprintf(sql + l, sizeof(sql) - l, " WHERE %s", where); }
    } else if (!full && peek(ps).type == TOK_CREATE && peek2_ident(ps, "EVENT")) {
        // P4.1: SHOW CREATE EVENT [db.]nome, nel formato di MySQL (mysqldump --events lo rimette nel dump)
        consume(ps);
        consume(ps);
        Token a = consume(ps);
        if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected an event name", a); return NULL; }
        copy_text(ps, table, sizeof(table), a.text);
        if (match(ps, TOK_DOT)) {
            Token b = consume(ps);
            if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected an event name", b); return NULL; }
            memcpy(db, table, sizeof(db));
            copy_text(ps, table, sizeof(table), b.text);
        }
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        sql_quote(tq, sizeof(tq), table);
        snprintf(sql, sizeof(sql),
                 "SELECT EVENT_NAME AS `Event`, SQL_MODE AS `sql_mode`, TIME_ZONE AS `time_zone`, CONCAT('CREATE DEFINER=`', "
                 "SUBSTRING_INDEX(DEFINER, '@', 1), '`@`', SUBSTRING_INDEX(DEFINER, '@', -1), '` EVENT `', EVENT_NAME, '` ON SCHEDULE ', "
                 "IF(EVENT_TYPE = 'ONE TIME', CONCAT('AT ''', EXECUTE_AT, ''''), CONCAT('EVERY ', "
                 "IF(INTERVAL_FIELD IN ('SECOND', 'MINUTE', 'HOUR', 'DAY', 'WEEK', 'MONTH', 'QUARTER', 'YEAR'), INTERVAL_VALUE, "
                 "CONCAT('''', INTERVAL_VALUE, '''')), ' ', INTERVAL_FIELD, ' STARTS ''', STARTS, '''', "
                 "IF(ENDS IS NULL, '', CONCAT(' ENDS ''', ENDS, ''''))))," 
                 "' ON COMPLETION ', ON_COMPLETION, IF(STATUS = 'ENABLED', ' ENABLE', IF(STATUS = 'DISABLED', ' DISABLE', ' DISABLE ON SLAVE')), "
                 "IF(EVENT_COMMENT = '', '', CONCAT(' COMMENT ''', REPLACE(EVENT_COMMENT, '''', ''''''), '''')), ' DO ', EVENT_DEFINITION) "
                 "AS `Create Event`, CHARACTER_SET_CLIENT AS `character_set_client`, COLLATION_CONNECTION AS `collation_connection`, "
                 "DATABASE_COLLATION AS `Database Collation` FROM information_schema.EVENTS WHERE EVENT_SCHEMA = %s AND EVENT_NAME = %s",
                 schema, tq);
    } else if (!full && peek(ps).type == TOK_CREATE && next_is(ps, 1, TOK_TRIGGER)) {
        // SHOW CREATE TRIGGER [db.]nome (mysqldump, per ogni trigger di SHOW TRIGGERS)
        consume(ps);
        consume(ps);
        Token a = consume(ps);
        if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a trigger name", a); return NULL; }
        copy_text(ps, table, sizeof(table), a.text);
        if (match(ps, TOK_DOT)) {
            Token b = consume(ps);
            if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a trigger name", b); return NULL; }
            memcpy(db, table, sizeof(db));
            copy_text(ps, table, sizeof(table), b.text);
        }
        if (db[0]) sql_quote(schema, sizeof(schema), db); else snprintf(schema, sizeof(schema), "DATABASE()");
        sql_quote(tq, sizeof(tq), table);
        snprintf(sql, sizeof(sql),
                 "SELECT TRIGGER_NAME AS `Trigger`, SQL_MODE AS `sql_mode`, CONCAT('CREATE TRIGGER `', TRIGGER_NAME, '` ', "
                 "ACTION_TIMING, ' ', EVENT_MANIPULATION, ' ON `', EVENT_OBJECT_TABLE, '` FOR EACH ROW ', ACTION_STATEMENT) "
                 "AS `SQL Original Statement`, 'utf8mb4' AS `character_set_client`, 'utf8mb4_general_ci' AS `collation_connection`, "
                 "'utf8mb4_general_ci' AS `Database Collation`, CREATED AS `Created` FROM information_schema.TRIGGERS "
                 "WHERE TRIGGER_SCHEMA = %s AND TRIGGER_NAME = %s", schema, tq);
    } else if (!full && (ident_is(ps, "PROCEDURE") || ident_is(ps, "FUNCTION")) && peek2_ident(ps, "STATUS")) {
        // SHOW PROCEDURE | FUNCTION STATUS [LIKE 'x' | WHERE ...] (phpMyAdmin, Workbench, DBeaver)
        bool fn = ident_is(ps, "FUNCTION");
        consume(ps); consume(ps);
        if (!show_filter(ps, "ROUTINE_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql),
                 "SELECT * FROM (SELECT ROUTINE_SCHEMA AS `Db`, ROUTINE_NAME AS `Name`, ROUTINE_TYPE AS `Type`, DEFINER AS `Definer`, "
                 "LAST_ALTERED AS `Modified`, CREATED AS `Created`, SECURITY_TYPE AS `Security_type`, ROUTINE_COMMENT AS `Comment`, "
                 "'utf8mb4' AS `character_set_client`, 'utf8mb4_general_ci' AS `collation_connection`, "
                 "'utf8mb4_general_ci' AS `Database Collation` FROM information_schema.ROUTINES WHERE ROUTINE_TYPE = '%s'%s) AS r",
                 fn ? "FUNCTION" : "PROCEDURE", like);
        if (where[0]) { size_t l = strlen(sql); snprintf(sql + l, sizeof(sql) - l, " WHERE %s", where); }
    } else if (!full && peek(ps).type == TOK_CREATE && (peek2_ident(ps, "PROCEDURE") || peek2_ident(ps, "FUNCTION"))) {
        // SHOW CREATE PROCEDURE | FUNCTION nome
        consume(ps);
        bool fn = ident_is(ps, "FUNCTION");
        consume(ps);
        Token d = consume(ps);
        if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the routine name", d); return NULL; }
        char nm[64], nq[200];
        copy_text(ps, nm, sizeof(nm), d.text);
        if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); copy_text(ps, nm, sizeof(nm), consume(ps).text); }
        sql_quote(nq, sizeof(nq), nm);
        snprintf(sql, sizeof(sql),
                 "SELECT ROUTINE_NAME AS `%s`, '' AS `sql_mode`, CONCAT('CREATE %s `', ROUTINE_NAME, '`', ROUTINE_DEFINITION) AS `Create %s`, "
                 "'utf8mb4' AS `character_set_client`, 'utf8mb4_general_ci' AS `collation_connection`, 'utf8mb4_general_ci' AS `Database Collation` "
                 "FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = DATABASE() AND ROUTINE_TYPE = '%s' AND ROUTINE_NAME = %s",
                 fn ? "Function" : "Procedure", fn ? "FUNCTION" : "PROCEDURE", fn ? "Function" : "Procedure", fn ? "FUNCTION" : "PROCEDURE", nq);
    } else if (!full && (ident_is(ps, "VARIABLES") || ((ident_is(ps, "GLOBAL") || ident_is(ps, "SESSION")) && peek2_ident(ps, "VARIABLES")))) {
        if (!ident_is(ps, "VARIABLES")) consume(ps);
        consume(ps);
        if (!show_filter(ps, "VARIABLE_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT * FROM (SELECT VARIABLE_NAME AS `Variable_name`, VARIABLE_VALUE AS `Value` "
                 "FROM information_schema.SESSION_VARIABLES WHERE 1 = 1%s) AS v", like);
        if (where[0]) { size_t l = strlen(sql); snprintf(sql + l, sizeof(sql) - l, " WHERE %s", where); }
    } else if (!full && ((ident_is(ps, "STATUS") && (next_is(ps, 1, TOK_LIKE) || next_is(ps, 1, TOK_WHERE))) ||
                         ((ident_is(ps, "GLOBAL") || ident_is(ps, "SESSION")) && peek2_ident(ps, "STATUS")))) {
        // SHOW [GLOBAL | SESSION] STATUS [LIKE | WHERE] (P4.5): i contatori con i nomi di MySQL. SHOW STATUS da solo
        // resta il riepilogo di SegVault (cache delle pagine, log)
        if (!ident_is(ps, "STATUS")) consume(ps);
        consume(ps);
        if (!show_filter(ps, "VARIABLE_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT * FROM (SELECT VARIABLE_NAME AS `Variable_name`, VARIABLE_VALUE AS `Value` "
                 "FROM information_schema.GLOBAL_STATUS WHERE 1 = 1%s) AS v", like);
        if (where[0]) { size_t l = strlen(sql); snprintf(sql + l, sizeof(sql) - l, " WHERE %s", where); }
    } else if (!full && ident_is(ps, "ENGINES")) {
        consume(ps);
        snprintf(sql, sizeof(sql), "SELECT ENGINE AS `Engine`, SUPPORT AS `Support`, COMMENT AS `Comment`, TRANSACTIONS AS `Transactions`, "
                 "XA AS `XA`, SAVEPOINTS AS `Savepoints` FROM information_schema.ENGINES");
    } else if (!full && (ident_is(ps, "CHARSET") || (ident_is(ps, "CHARACTER") && (next_is(ps, 1, TOK_SET) || peek2_ident(ps, "SET"))))) {
        if (ident_is(ps, "CHARACTER")) consume(ps);
        consume(ps);
        if (!show_filter(ps, "CHARACTER_SET_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT CHARACTER_SET_NAME AS `Charset`, DESCRIPTION AS `Description`, DEFAULT_COLLATE_NAME AS "
                 "`Default collation`, MAXLEN AS `Maxlen` FROM information_schema.CHARACTER_SETS WHERE 1 = 1%s", like);
    } else if (!full && ident_is(ps, "COLLATION")) {
        consume(ps);
        if (!show_filter(ps, "COLLATION_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT COLLATION_NAME AS `Collation`, CHARACTER_SET_NAME AS `Charset`, ID AS `Id`, IS_DEFAULT AS "
                 "`Default`, IS_COMPILED AS `Compiled`, SORTLEN AS `Sortlen`, PAD_ATTRIBUTE AS `Pad_attribute` "
                 "FROM information_schema.COLLATIONS WHERE 1 = 1%s", like);
    } else if (ident_is(ps, "PROCESSLIST")) {
        consume(ps);
        snprintf(sql, sizeof(sql), "SELECT ID AS `Id`, USER AS `User`, HOST AS `Host`, DB AS `db`, COMMAND AS `Command`, TIME AS `Time`, "
                 "STATE AS `State`, INFO AS `Info` FROM information_schema.PROCESSLIST");
    } else if (!full && (ident_is(ps, "WARNINGS") || ident_is(ps, "ERRORS") || ident_is(ps, "PLUGINS"))) {
        bool plugins = ident_is(ps, "PLUGINS");
        consume(ps);
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);    // LIMIT ...
        if (plugins) snprintf(sql, sizeof(sql), "SELECT PLUGIN_NAME AS `Name`, PLUGIN_STATUS AS `Status`, PLUGIN_TYPE AS `Type` FROM information_schema.PLUGINS");
        else snprintf(sql, sizeof(sql), "SELECT STATE AS `Level`, ID AS `Code`, INFO AS `Message` FROM information_schema.PROCESSLIST");
    } else {
        ps->pos = save;
        return NULL;
    }
    if (!ps->result->success) return NULL;
    if (where[0]) {                                            // SHOW ... WHERE: filtro sul risultato
        char wrapped[sizeof(sql) + sizeof(where) + 64];
        snprintf(wrapped, sizeof(wrapped), "SELECT * FROM (%s) AS show_result WHERE %s", sql, where);
        return parse_generated(ps, wrapped);
    }
    return parse_generated(ps, sql);
}

// attributi dopo il tipo in MODIFY / CHANGE: NOT NULL, NULL e DEFAULT vanno nel nodo del cambio di tipo e si applicano
// nella stessa riscrittura delle righe, quindi tutto o niente (AUD-9: prima erano passi ALTER separati e un NOT NULL
// fallito lasciava il tipo già cambiato). Gli altri attributi (COMMENT, AFTER, CHARACTER SET, ...) sono accettati
static void parse_modify_attrs(ParserState* ps, ASTNode* n) {
    while (ps->result->success && peek(ps).type != TOK_COMMA && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
        if (peek(ps).type == TOK_NOT && next_is(ps, 1, TOK_NULL)) { consume(ps); consume(ps); n->alter_table.modify_nn = 1; continue; }
        if (peek(ps).type == TOK_NULL) { consume(ps); n->alter_table.modify_nn = -1; continue; }
        if (ident_is(ps, "DEFAULT")) {
            consume(ps);
            ColumnDef* d = &n->alter_table.alter_def;
            if (parse_default_value(ps, d->default_val, sizeof(d->default_val))) { d->has_default = true; n->alter_table.modify_def = true; }
            continue;
        }
        consume(ps);
    }
}

// un'operazione di ALTER TABLE (dopo il nome della tabella)
static void parse_alter_op(ParserState* ps, ASTNode* n) {
            // ALTER TABLE t DISABLE / ENABLE KEYS (ogni tabella di un dump di mysqldump): in MySQL vale solo per MyISAM,
            // InnoDB lo ignora; qui nessun effetto (gli indici si aggiornano a ogni riga)
            if ((ident_is(ps, "DISABLE") || ident_is(ps, "ENABLE")) && peek2_ident(ps, "KEYS")) {
                consume(ps);
                consume(ps);
                n->alter_table.noop = true;
                return;
            }
            // MySQL: CHANGE [COLUMN] vecchio nuovo tipo [attributi]: RENAME COLUMN (se il nome cambia) + tipo
            if (ident_is(ps, "CHANGE")) {
                consume(ps);
                if (ident_is(ps, "COLUMN")) consume(ps);
                Token a = consume(ps);
                if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the column name after CHANGE", a); return; }
                int save = ps->pos;
                Token b = consume(ps);
                if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the new column name", b); return; }
                (void)save;
                ColumnDef* d = &n->alter_table.alter_def;
                memset(d, 0, sizeof(*d));
                if (!parse_type_spec(ps, d)) { if (ps->result->success) parse_fail(ps, "Expected the column type", peek(ps)); return; }
                copy_text(ps, n->alter_table.alter_col, sizeof(n->alter_table.alter_col), a.text);
                n->alter_table.alter_kind = ALT_TYPE;
                if (strcasecmp(a.text, b.text)) {                 // nome nuovo: prima il tipo, poi RENAME COLUMN
                    ASTNode* rn = sv_calloc(1, sizeof(ASTNode));
                    if (!rn) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    rn->type = NODE_ALTER_TABLE;
                    sv_strlcpy(rn->alter_table.table_name, sizeof(rn->alter_table.table_name), n->alter_table.table_name);
                    copy_text(ps, rn->alter_table.rename_from, sizeof(rn->alter_table.rename_from), a.text);
                    copy_text(ps, rn->alter_table.rename_to, sizeof(rn->alter_table.rename_to), b.text);
                    rn->chain = n->chain;
                    n->chain = rn;
                }
                parse_modify_attrs(ps, n);                       // NOT NULL / NULL / DEFAULT con il tipo (prima del RENAME)
                return;
            }
            if (match(ps, TOK_RENAME) && ident_is(ps, "COLUMN")) {         // RENAME COLUMN a TO b
                consume(ps);
                Token a = consume(ps);
                if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the column name after RENAME COLUMN", a); return; }
                if (!expect(ps, TOK_TO)) return;
                Token b = consume(ps);
                if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the new column name after TO", b); return; }
                copy_text(ps, n->alter_table.rename_from, sizeof(n->alter_table.rename_from), a.text);
                copy_text(ps, n->alter_table.rename_to, sizeof(n->alter_table.rename_to), b.text);
            } else if (ps->tokens->tokens[ps->pos - 1].type == TOK_RENAME) {
                expect(ps, TOK_TO);
                Token nn = consume(ps);
                if (nn.type != TOK_IDENTIFIER) parse_fail(ps, "Expected the new table name after RENAME TO", nn);
                copy_text(ps, n->alter_table.new_name, sizeof(n->alter_table.new_name), nn.text);
            } else if (ident_is(ps, "ADD")) {
                // ALTER TABLE t ADD [CONSTRAINT nome] PRIMARY KEY | UNIQUE | FOREIGN KEY | CHECK ...
                consume(ps);
                // ADD {INDEX | KEY | FULLTEXT [INDEX] | SPATIAL [INDEX]} [nome] (colonne): CREATE INDEX (Laravel, Doctrine)
                if (peek(ps).type == TOK_INDEX || peek(ps).type == TOK_KEY || ident_is(ps, "FULLTEXT") || ident_is(ps, "SPATIAL")) {
                    if (ident_is(ps, "FULLTEXT") || ident_is(ps, "SPATIAL")) { consume(ps); if (peek(ps).type == TOK_INDEX || peek(ps).type == TOK_KEY) consume(ps); }
                    else consume(ps);
                    char iname[64] = "";
                    if (peek(ps).type == TOK_IDENTIFIER) copy_text(ps, iname, sizeof(iname), consume(ps).text);
                    if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' and the index columns", peek(ps)); return; }
                    Token c0 = consume(ps);
                    if (c0.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in the index", c0); return; }
                    while (peek(ps).type != TOK_RPAREN && peek(ps).type != TOK_EOF) consume(ps);    // altre colonne, prefissi, ASC / DESC
                    match(ps, TOK_RPAREN);
                    if (ident_is(ps, "USING")) { consume(ps); consume(ps); }
                    ASTNode* ix = sv_calloc(1, sizeof(ASTNode));
                    if (!ix) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    ix->type = NODE_CREATE_INDEX;
                    if (!iname[0]) snprintf(iname, sizeof(iname), "%.24s_%.24s_index", n->alter_table.table_name, c0.text);
                    sv_strlcpy(ix->create_index.index_name, sizeof(ix->create_index.index_name), iname);
                    sv_strlcpy(ix->create_index.table_name, sizeof(ix->create_index.table_name), n->alter_table.table_name);
                    copy_text(ps, ix->create_index.col_name, sizeof(ix->create_index.col_name), c0.text);
                    n->alter_table.noop = true;
                    n->chain = ix;
                    return;
                }
                if (ident_is(ps, "COLUMN") || (peek(ps).type == TOK_IDENTIFIER && !ident_is(ps, "CONSTRAINT") &&
                    !ident_is(ps, "PRIMARY") && !ident_is(ps, "UNIQUE") && !ident_is(ps, "FOREIGN") && !ident_is(ps, "CHECK"))) {
                    if (ident_is(ps, "COLUMN")) consume(ps);           // ADD [COLUMN] nome tipo modificatori
                    ASTNode* def = sv_calloc(1, sizeof(ASTNode));
                    if (!def) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    def->type = NODE_CREATE_TABLE;
                    n->alter_table.add_column = def;
                    parse_column_def(ps, def);
                    // AFTER colonna | FIRST di MySQL: accettati (la colonna nuova va in fondo)
                    if (match(ps, TOK_AFTER)) consume(ps);
                    else if (ident_is(ps, "FIRST")) consume(ps);
                    return;
                }
                ConstraintDef* c = &n->alter_table.add;
                memset(c, 0, sizeof(*c));
                if (ident_is(ps, "CONSTRAINT")) {
                    consume(ps);
                    Token nm = consume(ps);
                    if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a name after CONSTRAINT", nm); return; }
                    copy_text(ps, c->name, sizeof(c->name), nm.text);
                }
                if (!parse_table_constraint(ps, c))
                    parse_fail(ps, "Expected PRIMARY KEY, UNIQUE, FOREIGN KEY or CHECK after ADD", peek(ps));
                n->alter_table.has_add = true;
            } else if (match(ps, TOK_DROP)) {
                if (peek(ps).type == TOK_INDEX || peek(ps).type == TOK_KEY) {   // DROP {INDEX | KEY} nome
                    consume(ps);
                    Token in = consume(ps);
                    if (in.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the index name", in); return; }
                    ASTNode* ix = sv_calloc(1, sizeof(ASTNode));
                    if (!ix) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    ix->type = NODE_DROP_INDEX;
                    copy_text(ps, ix->drop_index.index_name, sizeof(ix->drop_index.index_name), in.text);
                    sv_strlcpy(ix->drop_index.table_name, sizeof(ix->drop_index.table_name), n->alter_table.table_name);
                    n->alter_table.noop = true;
                    n->chain = ix;
                    return;
                }
                if (ident_is(ps, "PRIMARY") && next_is(ps, 1, TOK_KEY)) {       // DROP PRIMARY KEY: il vincolo della chiave
                    consume(ps); consume(ps);
                    snprintf(n->alter_table.drop_constraint, sizeof(n->alter_table.drop_constraint), "PRIMARY");
                    return;
                }
                if (ident_is(ps, "CHECK") && next_is(ps, 1, TOK_IDENTIFIER)) {   // DROP CHECK nome (MySQL 8)
                    consume(ps);
                    Token ck = consume(ps);
                    copy_text(ps, n->alter_table.drop_constraint, sizeof(n->alter_table.drop_constraint), ck.text);
                    n->alter_table.drop_kind = CONS_CHECK;
                    return;
                }
                if (ident_is(ps, "FOREIGN") && next_is(ps, 1, TOK_KEY)) {       // DROP FOREIGN KEY nome (MySQL)
                    consume(ps); consume(ps);
                    Token fk = consume(ps);
                    if (fk.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the foreign key name", fk); return; }
                    copy_text(ps, n->alter_table.drop_constraint, sizeof(n->alter_table.drop_constraint), fk.text);
                    n->alter_table.drop_kind = CONS_FOREIGN;
                    return;
                }
                if (!ident_is(ps, "CONSTRAINT")) {                          // DROP [COLUMN] nome
                    if (ident_is(ps, "COLUMN")) consume(ps);
                    Token c = consume(ps);
                    if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the column name after DROP", c); return; }
                    copy_text(ps, n->alter_table.drop_column, sizeof(n->alter_table.drop_column), c.text);
                    return;
                }
                consume(ps);
                Token nm = consume(ps);
                if (nm.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the constraint name", nm); return; }
                copy_text(ps, n->alter_table.drop_constraint, sizeof(n->alter_table.drop_constraint), nm.text);
            } else if (match(ps, TOK_ALTER) || ident_is(ps, "MODIFY")) {
                // ALTER [COLUMN] c TYPE t | SET DATA TYPE t | SET DEFAULT v | DROP DEFAULT | SET / DROP NOT NULL
                bool modify = ps->tokens->tokens[ps->pos - 1].type != TOK_ALTER;
                if (modify) consume(ps);
                if (ident_is(ps, "COLUMN")) consume(ps);
                Token c = consume(ps);
                if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the column name", c); return; }
                copy_text(ps, n->alter_table.alter_col, sizeof(n->alter_table.alter_col), c.text);
                ColumnDef* d = &n->alter_table.alter_def;
                memset(d, 0, sizeof(*d));
                if (modify) {                                     // MODIFY c tipo [attributi di MySQL: accettati]
                    n->alter_table.alter_kind = ALT_TYPE;
                    parse_type_spec(ps, d);
                    parse_modify_attrs(ps, n);
                    return;
                }
                if (ident_is(ps, "TYPE")) { consume(ps); n->alter_table.alter_kind = ALT_TYPE; parse_type_spec(ps, d); return; }
                bool set = match(ps, TOK_SET);
                if (!set && !match(ps, TOK_DROP)) { parse_fail(ps, "Expected TYPE, SET or DROP after the column name", peek(ps)); return; }
                if (set && ident_is(ps, "DATA")) {
                    consume(ps);
                    if (!ident_is(ps, "TYPE")) { parse_fail(ps, "Expected TYPE after SET DATA", peek(ps)); return; }
                    consume(ps);
                    n->alter_table.alter_kind = ALT_TYPE;
                    parse_type_spec(ps, d);
                } else if (ident_is(ps, "DEFAULT")) {
                    consume(ps);
                    n->alter_table.alter_kind = set ? ALT_SET_DEFAULT : ALT_DROP_DEFAULT;
                    if (set) { parse_default_value(ps, d->default_val, sizeof(d->default_val)); d->has_default = true; }
                } else if (match(ps, TOK_NOT)) {
                    if (!match(ps, TOK_NULL)) { parse_fail(ps, "Expected NULL after NOT", peek(ps)); return; }
                    n->alter_table.alter_kind = set ? ALT_SET_NOT_NULL : ALT_DROP_NOT_NULL;
                } else {
                    parse_fail(ps, set ? "Expected DATA TYPE, DEFAULT or NOT NULL after SET" : "Expected DEFAULT or NOT NULL after DROP", peek(ps));
                }
            } else {
                parse_fail(ps, "Expected RENAME, ADD, DROP, CHANGE, MODIFY or ALTER after ALTER TABLE name", peek(ps));
            }
}

static ASTNode* parse_statement(ParserState* ps) {
    ASTNode* n = sv_calloc(1, sizeof(ASTNode));
    if (!n) return NULL;
    Token t = peek(ps);
    if (ident_is(ps, "CALL") && next_is(ps, 1, TOK_IDENTIFIER)) { parse_call_stmt(ps, n); return n; }
    // MERGE INTO t [AS a] USING s [AS b] ON cond {WHEN [NOT] MATCHED [AND cond] THEN UPDATE SET ... | DELETE | INSERT ...}
    if (ident_is(ps, "MERGE") && next_is(ps, 1, TOK_INTO)) { consume(ps); consume(ps); parse_merge(ps, n); return n; }
    // TABLE t (standard) = SELECT * FROM t
    if (t.type == TOK_TABLE && next_is(ps, 1, TOK_IDENTIFIER)) {
        consume(ps);
        n->type = NODE_SELECT;
        ASTExpr* star = new_expr(EXPR_STAR);
        if (!star) { parse_fail(ps, "Out of memory", t); return n; }
        if (!ast_select_push(n, star)) { ast_expr_free(star); parse_fail(ps, "Out of memory", t); return n; }
        Token tn = table_tok(ps);
        copy_text(ps, n->select_stmt.table_name, sizeof(n->select_stmt.table_name), tn.text);
        parse_order_limit(ps, n);
        return n;
    }
    // VALUES (1, 2), (3, 4) come istruzione (standard): righe di costanti
    if (t.type == TOK_VALUES && next_is(ps, 1, TOK_LPAREN)) { free(n); ASTNode* q = parse_values_rows(ps); if (q) parse_order_limit(ps, q); return q; }
    // RELEASE SAVEPOINT x, LOCK TABLES ..., UNLOCK TABLES: accettati (i lock li prendono già le transazioni)
    if ((ident_is(ps, "RELEASE") && next_is(ps, 1, TOK_SAVEPOINT)) ||
        ((ident_is(ps, "LOCK") || ident_is(ps, "UNLOCK")) && (peek2_ident(ps, "TABLES") || peek2_ident(ps, "TABLE")))) {
        n->type = NODE_SET;
        n->set_fk_checks = -1;
        n->set_sync = -1; n->set_evsched = -1;
        n->set_cache_mb = -1;
        n->set_iso = -1;
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        return n;
    }
    // FLUSH PRIVILEGES / TABLES / LOGS / STATUS ... (script d'installazione, mysqldump): accettati, non c'è niente da
    // svuotare (i permessi valgono subito, nessuna cache di tabelle). Non FLUSH ... WITH READ LOCK: un backup che conta su
    // quel lock per la consistenza non deve credere di averlo (START TRANSACTION WITH CONSISTENT SNAPSHOT invece)
    if (ident_is(ps, "FLUSH") && (next_is(ps, 1, TOK_IDENTIFIER) || next_is(ps, 1, TOK_TABLE))) {
        n->type = NODE_SET;
        n->set_fk_checks = -1;
        n->set_sync = -1; n->set_evsched = -1;
        n->set_cache_mb = -1;
        n->set_iso = -1;
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
            Token k = consume(ps);
            if (k.text && !strcasecmp(k.text, "READ") && ident_is(ps, "LOCK")) {
                parse_fail(ps, "FLUSH TABLES WITH READ LOCK is not supported: use START TRANSACTION WITH CONSISTENT SNAPSHOT for a consistent copy", k);
                return n;
            }
        }
        return n;
    }
    // RENAME TABLE a TO b (MySQL) = ALTER TABLE a RENAME TO b
    if (t.type == TOK_RENAME && next_is(ps, 1, TOK_TABLE)) {
        consume(ps); consume(ps);
        n->type = NODE_ALTER_TABLE;
        Token a = table_tok(ps);
        if (a.type != TOK_IDENTIFIER || !expect(ps, TOK_TO)) { if (ps->result->success) parse_fail(ps, "Expected RENAME TABLE a TO b", a); return n; }
        Token b = consume(ps);
        if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the new table name", b); return n; }
        copy_text(ps, n->alter_table.table_name, sizeof(n->alter_table.table_name), a.text);
        copy_text(ps, n->alter_table.new_name, sizeof(n->alter_table.new_name), b.text);
        if (peek(ps).type == TOK_COMMA) parse_fail(ps, "Rename one table per statement", peek(ps));
        return n;
    }
    // START TRANSACTION [READ WRITE | READ ONLY | WITH CONSISTENT SNAPSHOT] = BEGIN (MySQL)
    if (ident_is(ps, "START") && next_is(ps, 1, TOK_TRANSACTION)) {
        consume(ps);
        consume(ps);
        n->type = NODE_BEGIN;
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        return n;
    }
    // CHECK | ANALYZE | OPTIMIZE | REPAIR  TABLE t [, t2 ...]   (manutenzione, come MySQL)
    if ((ident_is(ps, "ANALYZE") || ident_is(ps, "OPTIMIZE") || ident_is(ps, "REPAIR") || ident_is(ps, "CHECK")) &&
        next_is(ps, 1, TOK_TABLE)) {
        Token op = consume(ps);
        consume(ps);
        n->type = NODE_TABLE_MAINT;
        sv_strlcpy(n->maint.op, sizeof(n->maint.op), op.text);
        for (char* c = n->maint.op; *c; c++) *c = (char)toupper((unsigned char)*c);
        do {
            Token tn = table_tok(ps);
            if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", tn); return n; }
            if (!names_push(ps, &n->maint.tables, &n->maint.ntables, &n->maint.cap_tables, tn.text)) {
                parse_fail(ps, "Too many tables (max 65535)", tn);
                return n;
            }
        } while (match(ps, TOK_COMMA));
        while (ident_is(ps, "QUICK") || ident_is(ps, "FAST") || ident_is(ps, "MEDIUM") || ident_is(ps, "EXTENDED") ||
               ident_is(ps, "CHANGED") || word_is(ps, "FOR") || ident_is(ps, "UPGRADE")) consume(ps);   // opzioni di MySQL
        return n;
    }
    if (ident_is(ps, "BACKUP")) {                         // BACKUP [DATABASE] TO 'cartella'
        consume(ps);
        n->type = NODE_BACKUP;
        if (peek(ps).type == TOK_DATABASE) consume(ps);
        if (!expect(ps, TOK_TO)) return n;
        Token p = consume(ps);
        if (p.type != TOK_STRING || !p.text[0]) { parse_fail(ps, "Expected the backup folder as a string: BACKUP TO 'folder'", p); return n; }
        copy_text(ps, n->backup.path, sizeof(n->backup.path), p.text);
        return n;
    }

    switch (t.type) {
        case TOK_SELECT:
            free(n);
            return parse_query(ps);
        case TOK_INSERT:
            consume(ps);
            parse_insert(ps, n);
            break;
        case TOK_UPDATE:
            consume(ps);
            parse_update(ps, n);
            break;
        case TOK_DELETE: {
            consume(ps);
            parse_delete(ps, n);
            break;
        }
        case TOK_CREATE: {
            consume(ps);
            Token sub = consume(ps);
            bool temporary = false;                             // CREATE TEMPORARY TABLE
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "TEMPORARY") && peek(ps).type == TOK_TABLE) {
                temporary = true;
                sub = consume(ps);
            }
            bool or_replace = false;                            // CREATE OR REPLACE VIEW
            if (sub.type == TOK_OR && ident_is(ps, "REPLACE")) { consume(ps); or_replace = true; sub = consume(ps); }
            // opzioni MySQL delle viste (nei dump): ALGORITHM = x, DEFINER = `u`@`h`, SQL SECURITY x
            for (int g = 0; g < 4 && view_option(sub); g++) {
                while (peek(ps).type != TOK_VIEW && peek(ps).type != TOK_TRIGGER && peek(ps).type != TOK_EOF &&
                       peek(ps).type != TOK_SEMICOLON && !ident_is(ps, "PROCEDURE") && !ident_is(ps, "FUNCTION") &&
                       !ident_is(ps, "EVENT") && !view_option(peek(ps))) consume(ps);
                sub = consume(ps);
            }
            if (or_replace && sub.type != TOK_VIEW) { parse_fail(ps, "OR REPLACE is only supported for views", sub); break; }
            bool unique_index = false;                          // CREATE UNIQUE INDEX
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "UNIQUE") && peek(ps).type == TOK_INDEX) {
                unique_index = true;
                sub = consume(ps);
            }
            if (ident_is(ps, "IF")) {                            // CREATE ... IF NOT EXISTS
                consume(ps);
                if (!match(ps, TOK_NOT) || !match(ps, TOK_EXISTS)) { parse_fail(ps, "Expected IF NOT EXISTS", peek(ps)); break; }
                n->if_exists = true;
            }
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "SEQUENCE")) { parse_sequence(ps, n, 0); return n; }
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "EVENT")) { parse_event(ps, n, 0); return n; }
            if (sub.type == TOK_IDENTIFIER && sub.text && (!strcasecmp(sub.text, "PROCEDURE") || !strcasecmp(sub.text, "FUNCTION"))) {
                return parse_create_procedure(ps, n, !strcasecmp(sub.text, "FUNCTION"));
            } else if (sub.type == TOK_DATABASE || (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "SCHEMA"))) {
                n->type = NODE_CREATE_DB;                        // CREATE SCHEMA è un sinonimo (MySQL)
                Token dn = consume(ps);
                copy_text(ps, n->create_db.db_name, sizeof(n->create_db.db_name), dn.text);
                // opzioni di MySQL: [DEFAULT] CHARACTER SET / CHARSET / COLLATE [=] x, ENCRYPTION = 'N' (ignorate)
                while (peek(ps).type != TOK_EOF && peek(ps).type != TOK_SEMICOLON) consume(ps);
            } else if (sub.type == TOK_TRIGGER) {
                return parse_create_trigger(ps, n);
            } else if (sub.type == TOK_TABLE) {
                parse_create_table(ps, n);
                if (n->type == NODE_CREATE_TABLE) n->create_table.temporary = temporary;
            } else if (sub.type == TOK_INDEX) {
                // CREATE [UNIQUE] INDEX nome ON t (c1 [ASC|DESC] [, c2 ...]) [USING BTREE|HASH]
                n->type = NODE_CREATE_INDEX;
                Token in = consume(ps);
                copy_text(ps, n->create_index.index_name, sizeof(n->create_index.index_name), in.text);
                expect(ps, TOK_ON);
                Token tn = table_tok(ps);
                copy_text(ps, n->create_index.table_name, sizeof(n->create_index.table_name), tn.text);
                expect(ps, TOK_LPAREN);
                char cols[SV_MAX_KEY_COLS][64];
                int ncols = 0;
                while (ps->result->success) {
                    Token cn = consume(ps);
                    if (cn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in the index", cn); break; }
                    // oltre il limite un errore (AUD-5: prima le colonne dopo l'ottava sparivano in silenzio, e un
                    // UNIQUE su 10 colonne rifiutava righe valide che differivano nelle ultime)
                    if (ncols >= SV_MAX_KEY_COLS) { parse_fail(ps, "Too many columns in the index (max 16)", cn); break; }
                    copy_text(ps, cols[ncols++], sizeof(cols[0]), cn.text);
                    if (peek(ps).type == TOK_LPAREN) { consume(ps); consume(ps); expect(ps, TOK_RPAREN); }   // prefisso: col(10)
                    if (peek(ps).type == TOK_ASC || peek(ps).type == TOK_DESC) consume(ps);
                    if (match(ps, TOK_COMMA)) continue;
                    expect(ps, TOK_RPAREN);
                    break;
                }
                if (ident_is(ps, "USING")) { consume(ps); consume(ps); }
                if (ncols > 0) copy_text(ps, n->create_index.col_name, sizeof(n->create_index.col_name), cols[0]);
                for (int k = 0; k < ncols; k++) snprintf(n->create_index.cols[k], sizeof(n->create_index.cols[k]), "%.63s", cols[k]);
                n->create_index.ncols = ncols;
                if (unique_index && ps->result->success) {
                    // = ALTER TABLE t ADD CONSTRAINT nome UNIQUE (colonne): il vincolo fa da indice
                    char table[64], name[64];
                    sv_strlcpy(table, sizeof(table), n->create_index.table_name);
                    sv_strlcpy(name, sizeof(name), n->create_index.index_name);
                    memset(&n->alter_table, 0, sizeof(n->alter_table));
                    n->type = NODE_ALTER_TABLE;
                    sv_strlcpy(n->alter_table.table_name, sizeof(n->alter_table.table_name), table);
                    sv_strlcpy(n->alter_table.add.name, sizeof(n->alter_table.add.name), name);
                    n->alter_table.add.kind = CONS_UNIQUE;
                    n->alter_table.add.ncols = ncols;
                    for (int k = 0; k < ncols; k++) snprintf(n->alter_table.add.cols[k], sizeof(n->alter_table.add.cols[k]), "%.63s", cols[k]);
                    n->alter_table.has_add = true;
                }
                // più colonne: l'indice accelera tramite la prima (come il prefisso di un indice composto)
            } else if (sub.type == TOK_VIEW) {
                n->create_view.replace = or_replace;
                parse_view_def(ps, n);
            }
            break;
        }
        case TOK_ALTER: {
            consume(ps);
            if (ident_is(ps, "SEQUENCE")) { consume(ps); parse_sequence(ps, n, 2); break; }
            if (ident_is(ps, "DEFINER")) {                        // ALTER DEFINER = u@h EVENT (il definer resta chi l'ha creato)
                while (peek(ps).type != TOK_EOF && peek(ps).type != TOK_SEMICOLON && !ident_is(ps, "EVENT") && peek(ps).type != TOK_VIEW) consume(ps);
            }
            if (ident_is(ps, "EVENT")) { consume(ps); parse_event(ps, n, 1); break; }
            if (match(ps, TOK_VIEW)) {                            // ALTER VIEW v [(colonne)] AS SELECT ...
                n->create_view.alter = true;
                parse_view_def(ps, n);
                break;
            }
            expect(ps, TOK_TABLE);
            n->type = NODE_ALTER_TABLE;
            Token tn = table_tok(ps);
            copy_text(ps, n->alter_table.table_name, sizeof(n->alter_table.table_name), tn.text);
            // ALTER TABLE t op1, op2, ...: una catena di nodi (eseguiti in ordine)
            ASTNode* cur = n;
            for (;;) {
                parse_alter_op(ps, cur);
                while (cur->chain && cur->chain->type == NODE_ALTER_TABLE) cur = cur->chain;   // (CHANGE ne aggiunge uno)
                if (cur->chain) {                       // ADD / DROP INDEX: nodo dell'indice, poi un ALTER vuoto per le altre
                    ASTNode* hold = sv_calloc(1, sizeof(ASTNode));
                    if (!hold) { parse_fail(ps, "Out of memory", peek(ps)); break; }
                    hold->type = NODE_ALTER_TABLE;
                    hold->alter_table.noop = true;
                    sv_strlcpy(hold->alter_table.table_name, sizeof(hold->alter_table.table_name), n->alter_table.table_name);
                    cur->chain->chain = hold;
                    cur = hold;
                }
                if (!ps->result->success || !match(ps, TOK_COMMA)) break;
                ASTNode* nx = sv_calloc(1, sizeof(ASTNode));
                if (!nx) { parse_fail(ps, "Out of memory", peek(ps)); break; }
                nx->type = NODE_ALTER_TABLE;
                sv_strlcpy(nx->alter_table.table_name, sizeof(nx->alter_table.table_name), n->alter_table.table_name);
                cur->chain = nx;
                cur = nx;
            }
            break;
        }
        case TOK_DROP: {
            consume(ps);
            if (ident_is(ps, "SEQUENCE")) { consume(ps); parse_sequence(ps, n, 1); break; }
            Token sub = consume(ps);
            bool temporary = false;
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "TEMPORARY") && peek(ps).type == TOK_TABLE) {
                temporary = true;
                sub = consume(ps);
            }
            if (ident_is(ps, "IF")) {                            // DROP ... IF EXISTS
                consume(ps);
                if (!match(ps, TOK_EXISTS)) { parse_fail(ps, "Expected IF EXISTS", peek(ps)); break; }
                n->if_exists = true;
            }
            if (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "EVENT")) { parse_event(ps, n, 2); break; }
            if (sub.type == TOK_DATABASE || (sub.type == TOK_IDENTIFIER && sub.text && !strcasecmp(sub.text, "SCHEMA"))) {
                n->type = NODE_DROP_DB;
                Token dn = consume(ps);
                copy_text(ps, n->drop_db.db_name, sizeof(n->drop_db.db_name), dn.text);
            } else if (sub.type == TOK_TABLE) {
                n->type = NODE_DROP_TABLE;
                n->drop_table.temporary = temporary;
                Token tn = table_tok(ps);
                copy_text(ps, n->drop_table.table_name, sizeof(n->drop_table.table_name), tn.text);
                while (match(ps, TOK_COMMA)) {                    // DROP TABLE a, b, c
                    Token t2 = table_tok(ps);
                    if (t2.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", t2); break; }
                    if (!names_push(ps, &n->drop_table.more, &n->drop_table.nmore, &n->drop_table.cap_more, t2.text)) {
                        parse_fail(ps, "Too many tables (max 65535)", t2);
                        break;
                    }
                }
                if (ident_is(ps, "CASCADE") || ident_is(ps, "RESTRICT")) consume(ps);
            } else if (sub.type == TOK_VIEW) {
                n->type = NODE_DROP_VIEW;
                Token vn = consume(ps);
                copy_text(ps, n->drop_view.view_name, sizeof(n->drop_view.view_name), vn.text);
            } else if (sub.type == TOK_INDEX) {
                n->type = NODE_DROP_INDEX;
                Token in = consume(ps);
                copy_text(ps, n->drop_index.index_name, sizeof(n->drop_index.index_name), in.text);
                expect(ps, TOK_ON);
                Token tn = table_tok(ps);
                copy_text(ps, n->drop_index.table_name, sizeof(n->drop_index.table_name), tn.text);
            } else if (sub.type == TOK_IDENTIFIER && sub.text && (!strcasecmp(sub.text, "PROCEDURE") || !strcasecmp(sub.text, "FUNCTION"))) {
                n->type = NODE_DROP_PROCEDURE;
                n->drop_trigger.is_function = !strcasecmp(sub.text, "FUNCTION");
                Token pn = consume(ps);
                if (pn.type == TOK_IDENTIFIER && peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) { consume(ps); pn = consume(ps); }
                if (pn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the routine name", pn); break; }
                copy_text(ps, n->drop_trigger.name, sizeof(n->drop_trigger.name), pn.text);
            } else if (sub.type == TOK_TRIGGER) {
                n->type = NODE_DROP_TRIGGER;
                Token tg = consume(ps);
                copy_text(ps, n->drop_trigger.name, sizeof(n->drop_trigger.name), tg.text);
            }
            break;
        }
        case TOK_SET: {
            // SET @a = 1, @@session.x = y, NAMES utf8mb4, sql_mode = '...', FOREIGN_KEY_CHECKS = 0, TIME_ZONE = ...:
            // le variabili di sessione di MySQL. Si accettano tutte; FOREIGN_KEY_CHECKS cambia davvero i controlli
            consume(ps);
            n->type = NODE_SET;
            n->set_fk_checks = -1;
            n->set_sync = -1; n->set_evsched = -1;
            n->set_cache_mb = -1;
            n->set_iso = -1;
            int scope = -1;                                // GLOBAL / SESSION / LOCAL davanti alla prossima variabile
            while (peek(ps).type != TOK_EOF && peek(ps).type != TOK_SEMICOLON) {
                if (word_is(ps, "GLOBAL") || word_is(ps, "SESSION") || word_is(ps, "LOCAL")) {
                    scope = word_is(ps, "GLOBAL") ? 2 : 1;
                    consume(ps);
                    continue;
                }
                // SET [GLOBAL | SESSION] TRANSACTION ISOLATION LEVEL x [, READ WRITE | READ ONLY]: senza GLOBAL / SESSION
                // vale solo per la prossima transazione, come MySQL
                if (peek(ps).type == TOK_TRANSACTION) {
                    consume(ps);
                    for (;;) {
                        if (word_is(ps, "ISOLATION") && peek2_ident(ps, "LEVEL")) {
                            consume(ps); consume(ps);
                            int lv = -2;
                            if (word_is(ps, "SERIALIZABLE")) { consume(ps); lv = 3; }
                            else if (word_is(ps, "REPEATABLE") && peek2_ident(ps, "READ")) { consume(ps); consume(ps); lv = 2; }
                            else if (word_is(ps, "READ")) {
                                consume(ps);
                                if (word_is(ps, "COMMITTED")) { consume(ps); lv = 1; }
                                else if (word_is(ps, "UNCOMMITTED")) { consume(ps); lv = 0; }
                            }
                            if (lv == -2) { parse_fail(ps, "Expected READ UNCOMMITTED, READ COMMITTED, REPEATABLE READ or SERIALIZABLE", peek(ps)); break; }
                            n->set_iso = lv;
                            n->set_iso_scope = scope < 0 ? 0 : scope;
                        } else if (word_is(ps, "READ") && (peek2_ident(ps, "WRITE") || peek2_ident(ps, "ONLY"))) {
                            consume(ps); consume(ps);             // READ WRITE / READ ONLY: accettati
                        } else {
                            parse_fail(ps, "Expected ISOLATION LEVEL, READ WRITE or READ ONLY after SET TRANSACTION", peek(ps));
                            break;
                        }
                        if (!match(ps, TOK_COMMA)) break;
                    }
                    scope = -1;
                    continue;
                }
                {   // transaction_isolation = 'READ-COMMITTED' (anche tx_isolation, @@[global. | session.]...)
                    Token iv = peek(ps);
                    const char* nm = iv.type == TOK_IDENTIFIER && iv.text ? iv.text : "";
                    int sc = scope < 0 ? 1 : scope;
                    if (nm[0] == '@' && nm[1] == '@') nm += 2;
                    if (!strncasecmp(nm, "global.", 7)) { nm += 7; sc = 2; }
                    else if (!strncasecmp(nm, "session.", 8)) { nm += 8; sc = 1; }
                    else if (!strncasecmp(nm, "local.", 6)) { nm += 6; sc = 1; }
                    if ((!strcasecmp(nm, "transaction_isolation") || !strcasecmp(nm, "tx_isolation")) && next_is(ps, 1, TOK_EQ)) {
                        consume(ps); consume(ps);
                        Token v = consume(ps);
                        const char* vt = v.text ? v.text : "";
                        char norm[64];
                        size_t k = 0;
                        for (; vt[k] && k < sizeof(norm) - 1; k++) norm[k] = vt[k] == ' ' || vt[k] == '_' ? '-' : vt[k];
                        norm[k] = 0;
                        int lv = !strcasecmp(norm, "READ-UNCOMMITTED") ? 0 : !strcasecmp(norm, "READ-COMMITTED") ? 1 :
                                 !strcasecmp(norm, "REPEATABLE-READ") ? 2 : !strcasecmp(norm, "SERIALIZABLE") ? 3 :
                                 v.type == TOK_INTEGER && atoi(vt) >= 0 && atoi(vt) <= 3 ? atoi(vt) : -2;
                        n->set_iso = lv;
                        n->set_iso_scope = sc;
                        if (lv == -2) sv_strlcpy(n->set_iso_bad, sizeof(n->set_iso_bad), vt);
                        scope = -1;
                        if (!match(ps, TOK_COMMA)) break;
                        continue;
                    }
                }
                // @x = espr / @x := espr: variabile di sessione (l'espressione può contenere virgole fra parentesi)
                if (peek(ps).type == TOK_IDENTIFIER && peek(ps).text[0] == '@' && peek(ps).text[1] != '@' &&
                    (next_is(ps, 1, TOK_EQ) || next_is(ps, 1, TOK_ASSIGN))) {
                    Token v = consume(ps);
                    consume(ps);
                    ASTExpr* x = parse_expr(ps);
                    if (!x) break;
                    char (*nn)[64] = sv_realloc(n->set_names, sizeof(*n->set_names) * (size_t)(n->set_n + 1));
                    ASTExpr** ne = nn ? sv_realloc(n->set_exprs, sizeof(ASTExpr*) * (size_t)(n->set_n + 1)) : NULL;
                    if (nn) n->set_names = nn;
                    if (ne) n->set_exprs = ne;
                    if (!nn || !ne) { ast_expr_free(x); parse_fail(ps, "Out of memory", v); break; }
                    sv_strlcpy(n->set_names[n->set_n], 64, v.text + 1);
                    n->set_exprs[n->set_n++] = x;
                    if (!match(ps, TOK_COMMA)) break;
                    continue;
                }
                Token tk2 = consume(ps);
                // synchronous = OFF | NORMAL | FULL (anche @@[global.]synchronous): quando le conferme vanno su disco
                if (tk2.type == TOK_IDENTIFIER && tk2.text) {
                    const char* nm = tk2.text;
                    while (*nm == '@') nm++;
                    if (!strncasecmp(nm, "global.", 7)) nm += 7;
                    else if (!strncasecmp(nm, "session.", 8)) nm += 8;
                    if (!strcasecmp(nm, "cache_size") && match(ps, TOK_EQ)) {   // MB della cache delle pagine
                        Token v = consume(ps);
                        long mb = v.type == TOK_INTEGER ? atol(v.text) : -2;
                        n->set_cache_mb = mb >= 1 ? mb : -2;
                        continue;
                    }
                    if (!strcasecmp(nm, "event_scheduler") && match(ps, TOK_EQ)) {   // P4.1
                        Token v = consume(ps);
                        const char* vt = v.text ? v.text : "";
                        n->set_evsched = !strcasecmp(vt, "ON") || !strcmp(vt, "1") || !strcasecmp(vt, "TRUE") ? 1 :
                                         !strcasecmp(vt, "OFF") || !strcmp(vt, "0") || !strcasecmp(vt, "FALSE") || !strcasecmp(vt, "DISABLED") ? 0 : -2;
                        continue;
                    }
                    if (!strcasecmp(nm, "synchronous") && match(ps, TOK_EQ)) {
                        Token v = consume(ps);
                        const char* vt = v.text ? v.text : "";
                        n->set_sync = !strcasecmp(vt, "OFF") || !strcmp(vt, "0") ? 0 : !strcasecmp(vt, "NORMAL") || !strcmp(vt, "1") ? 1 :
                                      !strcasecmp(vt, "FULL") || !strcmp(vt, "2") ? 2 : -2;
                        continue;
                    }
                }
                if (tk2.type != TOK_IDENTIFIER || !tk2.text || strcasecmp(tk2.text, "FOREIGN_KEY_CHECKS")) continue;
                // il valore dopo '=' (anche @VAR: il ripristino a fine dump, che riaccende i controlli)
                if (match(ps, TOK_EQ)) {
                    Token v = consume(ps);
                    if (v.type == TOK_INTEGER) n->set_fk_checks = atoi(v.text) != 0;
                    else if (v.text && (!strcasecmp(v.text, "ON") || !strcasecmp(v.text, "TRUE"))) n->set_fk_checks = 1;
                    else if (v.text && (!strcasecmp(v.text, "OFF") || !strcasecmp(v.text, "FALSE"))) n->set_fk_checks = 0;
                    else n->set_fk_checks = 1;
                }
            }
            break;
        }
        case TOK_USE: {
            consume(ps);
            n->type = NODE_USE;
            Token dn = consume(ps);
            copy_text(ps, n->use_stmt.db_name, sizeof(n->use_stmt.db_name), dn.text);
            break;
        }
        case TOK_SHOW: {
            consume(ps);
            ASTNode* mysql_show = parse_show_mysql(ps);
            if (mysql_show || !ps->result->success) { free_node(n); return mysql_show; }
            n->type = NODE_SHOW;
            // SHOW DATABASES | TABLES | STATUS | CREATE TABLE t | CONSTRAINTS FROM t | INDEXES FROM t
            // (il tipo va in table_name, la tabella in table_alias)
            Token what = consume(ps);
            const char* kind = NULL;
            bool needs_table = false;
            if (!strcasecmp(what.text, "DATABASES")) kind = "DATABASES";
            else if (!strcasecmp(what.text, "TABLES")) kind = "TABLES";
            else if (!strcasecmp(what.text, "STATUS")) kind = "STATUS";
            else if (what.type == TOK_CREATE && match(ps, TOK_VIEW)) { kind = "CREATE VIEW"; needs_table = true; }
            else if (what.type == TOK_CREATE) { expect(ps, TOK_TABLE); kind = "CREATE"; needs_table = true; }
            else if (!strcasecmp(what.text, "FULL") && ident_is(ps, "TABLES")) { consume(ps); kind = "FULL TABLES"; }
            else if (!strcasecmp(what.text, "CONSTRAINTS")) { kind = "CONSTRAINTS"; needs_table = true; }
            else if (what.type == TOK_INDEX || !strcasecmp(what.text, "INDEXES") || !strcasecmp(what.text, "KEYS")) { kind = "INDEXES"; needs_table = true; }
            if (!kind) { parse_fail(ps, "Expected DATABASES, TABLES, FULL TABLES, STATUS, TRIGGERS, CREATE TABLE / VIEW, CONSTRAINTS or INDEXES after SHOW", what); break; }
            if ((!strcmp(kind, "TABLES") || !strcmp(kind, "FULL TABLES") || !strcmp(kind, "DATABASES")) && ps->result->success) {
                if (strcmp(kind, "DATABASES") && (match(ps, TOK_FROM) || match(ps, TOK_IN))) {   // SHOW TABLES FROM db
                    Token d = consume(ps);
                    if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); break; }
                    copy_text(ps, ps->qual_db, sizeof(ps->qual_db), d.text);
                }
                if (ident_is(ps, "LIKE") || peek(ps).type == TOK_LIKE) {                     // ... LIKE 'wp\_%'
                    consume(ps);
                    Token p = consume(ps);
                    if (p.type != TOK_STRING) { parse_fail(ps, "Expected a quoted pattern after LIKE", p); break; }
                    copy_text(ps, n->select_stmt.show_like, sizeof(n->select_stmt.show_like), p.text);
                    n->select_stmt.has_show_like = true;
                }
            }
            sv_strlcpy(n->select_stmt.table_name, sizeof(n->select_stmt.table_name), kind);
            if (needs_table) {
                if (strncmp(kind, "CREATE", 6) && !match(ps, TOK_FROM) && !match(ps, TOK_IN)) { parse_fail(ps, "Expected FROM table", peek(ps)); break; }
                Token tn = table_tok(ps);
                if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", tn); break; }
                copy_text(ps, n->select_stmt.table_alias, sizeof(n->select_stmt.table_alias), tn.text);
            }
            break;
        }
        case TOK_DESCRIBE: {
            consume(ps);
            n->type = NODE_DESCRIBE;
            if (peek(ps).type == TOK_TABLE) consume(ps);          // DESCRIBE TABLE t
            Token tn = table_tok(ps);
            if (tn.type == TOK_IDENTIFIER) {
                // table name stored in select_stmt.table_name for convenience
                copy_text(ps, n->select_stmt.table_name, sizeof(n->select_stmt.table_name), tn.text);
            } else {
                parse_fail(ps, "Expected a table name after DESCRIBE", tn);
            }
            break;
        }
        case TOK_EXPLAIN: {
            consume(ps);
            n->type = NODE_EXPLAIN;
            for (int k = 0; k < 2; k++) {                       // [ANALYZE] [FORMAT = JSON | TRADITIONAL | TREE], in un ordine o nell'altro
                if (ident_is(ps, "ANALYZE")) { consume(ps); n->explain.analyze = true; }
                if (ident_is(ps, "FORMAT")) {
                    consume(ps);
                    match(ps, TOK_EQ);
                    Token f = peek(ps);
                    if (f.type != TOK_IDENTIFIER || (strcasecmp(f.text, "JSON") && strcasecmp(f.text, "TRADITIONAL") && strcasecmp(f.text, "TREE"))) {
                        parse_fail(ps, "Expected FORMAT = JSON or FORMAT = TRADITIONAL", f);
                        break;
                    }
                    n->explain.json = !strcasecmp(f.text, "JSON");
                    consume(ps);
                }
            }
            if (!ps->result->success) break;
            if (!query_starts(ps, 0)) { parse_fail(ps, "EXPLAIN works with SELECT statements", peek(ps)); break; }
            n->explain.stmt = parse_query(ps);
            break;
        }
        case TOK_BEGIN: {
            consume(ps);
            n->type = NODE_BEGIN;
            if (!match(ps, TOK_TRANSACTION) && ident_is(ps, "WORK")) consume(ps);
            break;
        }
        case TOK_COMMIT: {
            consume(ps);
            n->type = NODE_COMMIT;
            if (ident_is(ps, "WORK")) consume(ps);
            break;
        }
        case TOK_ROLLBACK: {
            consume(ps);
            if (ident_is(ps, "WORK")) consume(ps);
            if (match(ps, TOK_TO)) {
                match(ps, TOK_SAVEPOINT);
                n->type = NODE_ROLLBACK_TO;
                Token sn = consume(ps);
                copy_text(ps, n->rollback_to.name, sizeof(n->rollback_to.name), sn.text);
            } else {
                n->type = NODE_ROLLBACK;
            }
            break;
        }
        case TOK_SAVEPOINT: {
            consume(ps);
            n->type = NODE_SAVEPOINT;
            Token sn = consume(ps);
            copy_text(ps, n->savepoint.name, sizeof(n->savepoint.name), sn.text);
            break;
        }
        case TOK_TRUNCATE: {
            consume(ps);
            n->type = NODE_TRUNCATE;
            expect(ps, TOK_TABLE);
            Token tn = table_tok(ps);
            copy_text(ps, n->delete_stmt.table_name, sizeof(n->delete_stmt.table_name), tn.text);
            break;
        }
        default:
            if (query_starts(ps, 0)) { free(n); return parse_query(ps); }   // WITH ...
            if (ident_is(ps, "CHECKPOINT")) { consume(ps); n->type = NODE_CHECKPOINT; break; }
            if (ident_is(ps, "VACUUM")) {
                consume(ps);
                n->type = NODE_VACUUM;
                if (ident_is(ps, "FULL")) { consume(ps); n->delete_stmt.num_targets = 1; }   // VACUUM FULL: compatta e accorcia
                break;
            }
            if (ident_is(ps, "REPLACE") && !next_is(ps, 1, TOK_LPAREN)) {   // MySQL: REPLACE [INTO] t ...
                consume(ps);
                parse_insert(ps, n);
                n->insert_stmt.mode = INS_REPLACE;
                break;
            }
            snprintf(ps->result->error, sizeof(ps->result->error),
                     "Unexpected token: %.200s at line %d", t.text, t.line);
            ps->result->success = false;
            free(n);
            return NULL;
    }
    // RETURNING espr [[AS] nome], ... | *
    if (ps->result->success && (n->type == NODE_INSERT || n->type == NODE_UPDATE || n->type == NODE_DELETE) && ident_is(ps, "RETURNING")) {
        consume(ps);
        int rcap = MAX_FUNC_ARGS;
        n->returning = sv_calloc((size_t)rcap, sizeof(ASTExpr*));
        if (!n->returning) { parse_fail(ps, "Out of memory", peek(ps)); return n; }
        do {
            if (n->nret >= SV_MAX_COLUMNS) {                  // (P3.12: erano 64)
                char m[64]; snprintf(m, sizeof(m), "Too many RETURNING expressions (max %d)", SV_MAX_COLUMNS);
                parse_fail(ps, m, peek(ps)); break;
            }
            if (!args_room(&n->returning, n->nret, &rcap)) { parse_fail(ps, "Out of memory", peek(ps)); break; }
            ASTExpr* e;
            if (peek(ps).type == TOK_STAR) { consume(ps); e = new_expr(EXPR_STAR); }
            else {
                e = parse_expr(ps);
                if (e && (match(ps, TOK_AS) || (peek(ps).type == TOK_IDENTIFIER))) {
                    Token al = consume(ps);
                    if (al.type != TOK_IDENTIFIER && al.type != TOK_STRING) parse_fail(ps, "Expected a name after AS", al);
                    else copy_text(ps, e->alias, sizeof(e->alias), al.text);
                }
            }
            if (!e) break;
            n->returning[n->nret++] = e;
        } while (ps->result->success && match(ps, TOK_COMMA));
    }
    return n;
}

// database dello statement dai nomi qualificati letti (ps->qual_db, ps->dbs): lo statement gira in quel database
// (db_api: exec_one; dentro una routine: rt_exec). false = memoria esaurita
static bool stmt_take_quals(ParserState* ps, ASTNode* stmt) {
    memcpy(stmt->qual_db, ps->qual_db, sizeof(stmt->qual_db));
    stmt->qual_mixed = ps->qual_db[0] && ps->plain_table;
    free(stmt->qual_dbs);
    stmt->qual_dbs = NULL;
    stmt->nqual_dbs = 0;
    if (ps->ndbs > 0) {
        stmt->qual_dbs = sv_malloc(sizeof(ps->dbs[0]) * (size_t)ps->ndbs);
        if (!stmt->qual_dbs) return false;
        memcpy(stmt->qual_dbs, ps->dbs, sizeof(ps->dbs[0]) * (size_t)ps->ndbs);
    }
    stmt->nqual_dbs = ps->ndbs;
    // SELECT con tabelle qualificate (non information_schema): ogni sorgente usa il suo database,
    // quelle senza database il corrente (come MySQL); niente cambio di database per lo statement
    if (stmt->type == NODE_SELECT && ps->ndbs > 0 && strcasecmp(ps->qual_db, "information_schema")) {
        stmt->qual_db[0] = '\0';
        stmt->qual_mixed = false;
    }
    // INSERT / UPDATE / DELETE su una tabella del database corrente con sorgenti qualificate: nessun cambio
    if ((stmt->type == NODE_INSERT || stmt->type == NODE_UPDATE || stmt->type == NODE_DELETE) && ps->ndbs > 0 &&
        !ps->first_qualified && strcasecmp(ps->qual_db, "information_schema")) {
        stmt->qual_db[0] = '\0';
        stmt->qual_mixed = false;
    }
    return true;
}

ParseResult* parser_parse(TokenList* tokens) {
    ParseResult* r = sv_calloc(1, sizeof(ParseResult));
    if (!r) return NULL;
    r->success = true;
    r->count = 0;
    r->capacity = 0;
    r->statements = NULL;

    ParserState ps;
    memset(&ps, 0, sizeof(ps));
    ps.tokens = tokens;
    ps.pos = 0;
    ps.result = r;
    ps.depth = 0;
    ps.qual_db[0] = '\0';
    ps.plain_table = false;

    // errori del lexer (stringa non chiusa o troppo lunga): sono più precisi di quelli del parser
    for (int i = 0; i < tokens->count; i++) {
        Token* t = &tokens->tokens[i];
        if (t->type == TOK_ERROR && strchr(t->text, ' ')) {
            snprintf(r->error, sizeof(r->error), "%.200s (line %d)", t->text, t->line);
            r->success = false;
            return r;
        }
    }

    while (peek(&ps).type != TOK_EOF) {
        ps.qual_db[0] = '\0';
        ps.plain_table = false;
        ps.ndbs = 0;
        ps.ntables = 0;
        ps.first_qualified = false;
        ASTNode* stmt = parse_statement(&ps);
        if (stmt) {
            if (!stmt_take_quals(&ps, stmt)) {              // senza l'elenco i permessi non si verificano: errore
                free_node(stmt);
                snprintf(r->error, sizeof(r->error), "Out of memory");
                r->success = false;
                return r;
            }
            add_stmt(&ps, stmt);
        }
        match(&ps, TOK_SEMICOLON);
        if (!ps.result->success) break;
    }

    return r;
}

ASTExpr* parser_parse_expr(TokenList* tokens, char* err, size_t errn) {
    ParseResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    ParserState ps = { .tokens = tokens, .pos = 0, .result = &r };
    ASTExpr* e = parse_expr(&ps);
    if (r.success && peek(&ps).type != TOK_EOF) parse_fail(&ps, "Unexpected text after the condition", peek(&ps));
    if (!r.success) { ast_expr_free(e); sv_strlcpy(err, errn, r.error); return NULL; }
    return e;
}

static void tf_free(TableFunc* t) {
    if (!t) return;
    for (int i = 0; i < t->nargs; i++) ast_expr_free(t->args[i]);
    free(t->cols);
    free(t->colnames);
    free(t);
}

bool ast_select_push(ASTNode* n, ASTExpr* e) {
    if (n->select_stmt.num_cols >= SV_MAX_COLUMNS) return false;
    if (n->select_stmt.num_cols >= n->select_stmt.cap_cols) {
        int nc = n->select_stmt.cap_cols ? n->select_stmt.cap_cols * 2 : 8;
        ASTExpr** nv = sv_try_realloc(n->select_stmt.columns, sizeof(ASTExpr*) * (size_t)nc);
        if (!nv) return false;
        n->select_stmt.columns = nv;
        n->select_stmt.cap_cols = nc;
    }
    n->select_stmt.columns[n->select_stmt.num_cols++] = e;
    return true;
}

bool ast_insert_push_col(ASTNode* n, char* name) {
    if (!name || n->insert_stmt.num_cols >= SV_MAX_COLUMNS) return false;
    if (n->insert_stmt.num_cols >= n->insert_stmt.cap_cols) {
        int nc = n->insert_stmt.cap_cols ? n->insert_stmt.cap_cols * 2 : 8;
        char** nv = sv_try_realloc(n->insert_stmt.columns, sizeof(char*) * (size_t)nc);
        if (!nv) return false;
        n->insert_stmt.columns = nv;
        n->insert_stmt.cap_cols = nc;
    }
    n->insert_stmt.columns[n->insert_stmt.num_cols++] = name;
    return true;
}

ColumnDef* ast_create_new_col(ASTNode* n) {
    if (n->create_table.num_columns >= SV_MAX_COLUMNS) return NULL;
    if (n->create_table.num_columns >= n->create_table.cap_columns) {
        int nc = n->create_table.cap_columns ? n->create_table.cap_columns * 2 : 8;
        ColumnDef* nv = sv_try_realloc(n->create_table.columns, sizeof(ColumnDef) * (size_t)nc);
        if (!nv) return NULL;
        n->create_table.columns = nv;
        n->create_table.cap_columns = nc;
    }
    ColumnDef* cd = &n->create_table.columns[n->create_table.num_columns];
    memset(cd, 0, sizeof(*cd));
    return cd;
}

static void free_node(ASTNode* n) {
    if (!n) return;
    free_node(n->chain);
    free(n->qual_dbs);
    for (int j = 0; j < n->nret; j++) ast_expr_free(n->returning[j]);
    free(n->returning);
    switch (n->type) {
        case NODE_SELECT:
            for (int j = 0; j < n->select_stmt.num_cols; j++) ast_expr_free(n->select_stmt.columns[j]);
            free(n->select_stmt.columns);
            free(n->select_stmt.into);
            ast_expr_free(n->select_stmt.where);
            ast_expr_free(n->select_stmt.having);
            for (int j = 0; j < n->select_stmt.num_joins; j++) {
                ast_expr_free(n->select_stmt.joins[j].condition);
                free_node(n->select_stmt.joins[j].sub);
                free(n->select_stmt.joins[j].using_cols);
            }
            free_node(n->select_stmt.from_sub);
            tf_free(n->select_stmt.from_tf);
            for (int j = 0; j < n->select_stmt.num_joins; j++) tf_free(n->select_stmt.joins[j].tf);
            free(n->select_stmt.joins);
            free_node(n->select_stmt.set_next);
            for (int j = 0; j < n->select_stmt.num_ctes; j++) { free_node(n->select_stmt.ctes[j].node); free(n->select_stmt.ctes[j].cols); }
            free(n->select_stmt.ctes);
            for (int j = 0; j < n->select_stmt.num_group; j++) ast_expr_free(n->select_stmt.group_exprs[j]);
            for (int j = 0; j < n->select_stmt.num_order; j++) ast_expr_free(n->select_stmt.order_exprs[j]);
            free(n->select_stmt.group_exprs);
            free(n->select_stmt.order_exprs); free(n->select_stmt.order_desc); free(n->select_stmt.order_nulls);
            break;
        case NODE_INSERT:
            for (int j = 0; j < n->insert_stmt.num_cols; j++) free(n->insert_stmt.columns[j]);
            free(n->insert_stmt.columns);
            for (int j = 0; j < n->insert_stmt.num_rows * n->insert_stmt.num_values; j++)
                ast_expr_free(n->insert_stmt.values[j]);
            free(n->insert_stmt.values);
            free_node(n->insert_stmt.select);
            for (int j = 0; j < n->insert_stmt.num_dup; j++) ast_expr_free(n->insert_stmt.dup_exprs[j]);
            free(n->insert_stmt.dup_exprs);
            free(n->insert_stmt.dup_cols);
            break;
        case NODE_CREATE_VIEW:
            free(n->create_view.definition);
            break;
        case NODE_CREATE_TRIGGER:
        case NODE_CREATE_PROCEDURE:
            free(n->create_trigger.body);
            break;
        case NODE_UPDATE:
            for (int j = 0; j < n->update_stmt.num_sets; j++) { ast_expr_free(n->update_stmt.set_exprs[j]); free(n->update_stmt.set_texts[j]); }
            free(n->update_stmt.set_exprs); free(n->update_stmt.set_texts);
            free(n->update_stmt.set_cols); free(n->update_stmt.set_tables);
            ast_expr_free(n->update_stmt.where);
            free(n->update_stmt.multi_from); free(n->update_stmt.multi_where); free(n->update_stmt.order_limit);
            break;
        case NODE_DELETE:
            ast_expr_free(n->delete_stmt.where);
            free(n->delete_stmt.multi_from); free(n->delete_stmt.multi_where); free(n->delete_stmt.order_limit);
            free(n->delete_stmt.targets);
            break;
        case NODE_EXPLAIN:
            free_node((ASTNode*)n->explain.stmt);
            break;
        case NODE_ALTER_TABLE:
            free_node(n->alter_table.add_column);
            break;
        case NODE_CREATE_TABLE:
            free(n->create_table.columns);
            free(n->create_table.cons);
            free(n->create_table.keys);
            free_node(n->create_table.as_select);
            break;
        case NODE_CALL:
            for (int j = 0; j < n->call.nargs; j++) ast_expr_free(n->call.args[j]);
            free(n->call.args);
            break;
        case NODE_MERGE:
            free(n->merge.source); free(n->merge.on);
            for (int w = 0; w < n->merge.nwhen; w++) {
                free(n->merge.when[w].cond);
                for (int j = 0; j < n->merge.when[w].n; j++) free(n->merge.when[w].vals[j]);
                free(n->merge.when[w].vals);
                free(n->merge.when[w].cols);
            }
            free(n->merge.when);
            break;
        case NODE_SET:
            for (int j = 0; j < n->set_n; j++) ast_expr_free(n->set_exprs[j]);
            free(n->set_exprs);
            free(n->set_names);
            break;
        case NODE_DROP_TABLE:
            free(n->drop_table.more);
            break;
        case NODE_TABLE_MAINT:
            free(n->maint.tables);
            break;
        case NODE_EVENT:
            ast_expr_free(n->event.at); ast_expr_free(n->event.every);
            ast_expr_free(n->event.starts); ast_expr_free(n->event.ends);
            free(n->event.comment); free(n->event.body);
            break;
        default:
            break;
    }
    free(n);
}

void parse_result_free(ParseResult* r) {
    if (!r) return;
    for (int i = 0; i < r->count; i++) free_node(r->statements[i]);
    free(r->statements);
    free(r);
}
