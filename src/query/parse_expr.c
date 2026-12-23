/*
SCOPO: espressioni: operatori con le loro precedenze, funzioni, forme speciali (CAST, EXTRACT, INTERVAL, ...), CASE, subquery, finestre.
       Diviso da parser.c (CR-M6); tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"

// ── espressioni ──
_Thread_local ExprSlab** g_expr_slab;

ASTExpr* new_expr(ExprType type) {
    if (g_expr_slab) {
        ExprSlab* s = *g_expr_slab;
        if (!s || s->used == s->cap) {
            int cap = s ? (s->cap < 256 ? s->cap * 2 : 256) : 8;   // cresce: un INSERT di una riga non paga 200 KB
            ExprSlab* b = sv_malloc(sizeof(ExprSlab) + sizeof(ASTExpr) * (size_t)cap);
            if (!b) return NULL;
            b->next = s; b->cap = cap; b->used = 0;
            *g_expr_slab = s = b;
        }
        ASTExpr* e = &s->e[s->used++];
        memset(e, 0, offsetof(ASTExpr, col_name));   // B2: non i 700 byte di nomi, solo stringhe vuote
        e->col_name[0] = e->table_name[0] = e->func[0] = e->alias[0] = '\0';
        e->type = type;
        e->slab = true;
        return e;
    }
    ASTExpr* e = sv_calloc(1, sizeof(ASTExpr));
    if (e) e->type = type;
    return e;
}

ASTExpr* new_binary(OpType op, ASTExpr* l, ASTExpr* r) {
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

bool next_is(ParserState* ps, int ahead, TokenType tt) {
    int i = ps->pos + ahead;
    return i < ps->tokens->count && ps->tokens->tokens[i].type == tt;
}

ASTExpr* parse_expr(ParserState* ps);
static ASTExpr* parse_additive(ParserState* ps);
static ASTExpr* mkfunc2(const char* name, ASTExpr* a, ASTExpr* b);
static bool is_interval(const ASTExpr* e);
bool peek2_ident(ParserState* ps, const char* w);
static ASTExpr* parse_match(ParserState* ps);
void parse_window_spec(ParserState* ps, WindowSpec* w);
static ASTExpr* op_call(ParserState* ps, const char* name, ASTExpr* a, ASTExpr* b);
static ASTExpr* json_call(const char* name, ASTExpr* a, ASTExpr* b);


bool ident_is(ParserState* ps, const char* word);
bool word_is(ParserState* ps, const char* word);
bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap);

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
bool query_starts(ParserState* ps, int ahead) {
    int i = ps->pos + ahead;
    if (i >= ps->tokens->count) return false;
    const Token* t = &ps->tokens->tokens[i];
    return t->type == TOK_SELECT || (t->type == TOK_IDENTIFIER && strcasecmp(t->text, "WITH") == 0);
}

// come query_starts, ma salta le '(' davanti: "(SELECT ...) UNION ..." (P4.27). Solo dove un'espressione non può stare
bool query_starts_p(ParserState* ps, int ahead) {
    int i = ps->pos + ahead;
    while (i < ps->tokens->count && ps->tokens->tokens[i].type == TOK_LPAREN) i++;
    return query_starts(ps, i - ps->pos);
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

#define SV_MAX_FUNC_ARGS 65535           // argomenti di una chiamata / valori di una riga (P3.12: erano 32, e
                                         // ORDER BY FIELD(ID, ...40 id...) di WordPress falliva)


// spazio per un argomento in più in *args (capacità *cap, raddoppiata quando serve); false = memoria esaurita
bool args_room(ASTExpr*** args, int n, int* cap) {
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
bool names_push(ParserState* ps, char (**arr)[SV_MAX_NAME_LEN], int* n, int* cap, const char* text) {
    if (*n >= 65535) return false;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        char (*na)[SV_MAX_NAME_LEN] = sv_realloc(*arr, sizeof(**arr) * (size_t)nc);
        if (!na) return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[*n][0] = '\0';
    copy_text(ps, (*arr)[(*n)++], SV_MAX_NAME_LEN, text);
    return true;
}

// una tabella bersaglio in più per DELETE a, b FROM … (limite: le tabelle di una JOIN)
bool del_target_push(ParserState* ps, ASTNode* n, Token t) {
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

static ASTExpr* mkstr(const char* text);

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
    // GET_FORMAT(DATE, 'USA'): il primo argomento è una parola, non una colonna
    if (!strcmp(e->func, "GET_FORMAT") && e->nargs && e->args[0]->type == EXPR_COLUMN && !e->args[0]->table_name[0]) {
        ASTExpr* w = mkstr(e->args[0]->col_name);
        if (w) { ast_expr_free(e->args[0]); e->args[0] = w; }
    }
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
void parse_window_spec(ParserState* ps, WindowSpec* w) {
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

// parole che valgono "adesso" senza parentesi (CURRENT_TIMESTAMP, ...): vedi sf_no_parens
static const char* const NOW_WORDS[] = { "CURRENT_TIMESTAMP", "CURRENT_DATE", "CURRENT_TIME", "LOCALTIME", "LOCALTIMESTAMP",
                                         "UTC_TIMESTAMP", "UTC_DATE", "UTC_TIME", "CURRENT_USER" };

static ASTExpr* sf_no_parens(ParserState* ps, Token t, const char* w, bool call) {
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

// CAST(x AS tipo), CONVERT(x, tipo), CONVERT(x USING cs)
static ASTExpr* sf_cast(ParserState* ps, Token t, const char* w, bool call) {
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

// TIMESTAMPDIFF(unità, a, b)
static ASTExpr* sf_timestampdiff(ParserState* ps, Token t, const char* w, bool call) {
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

// TRIM([LEADING|TRAILING|BOTH] [x] FROM s) / TRIM(s)
static ASTExpr* sf_trim(ParserState* ps, Token t, const char* w, bool call) {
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

// SUBSTRING(s FROM a [FOR b])
static ASTExpr* sf_substring(ParserState* ps, Token t, const char* w, bool call) {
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
static ASTExpr* sf_overlay(ParserState* ps, Token t, const char* w, bool call) {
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
static ASTExpr* sf_string_agg(ParserState* ps, Token t, const char* w, bool call) {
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

// GROUP_CONCAT([DISTINCT] e, ... [ORDER BY ...] [SEPARATOR 's'])
static ASTExpr* sf_group_concat(ParserState* ps, Token t, const char* w, bool call) {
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

    if (!call) return sf_no_parens(ps, t, w, call);
    if (!strcasecmp(w, "CAST") || !strcasecmp(w, "CONVERT")) return sf_cast(ps, t, w, call);   // CAST(x AS tipo), CONVERT(x, tipo), CONVERT(x USING cs)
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
    if (!strcasecmp(w, "TIMESTAMPDIFF") || !strcasecmp(w, "TIMESTAMPADD")) return sf_timestampdiff(ps, t, w, call);   // TIMESTAMPDIFF(unità, a, b)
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
    if (!strcasecmp(w, "TRIM")) return sf_trim(ps, t, w, call);   // TRIM([LEADING|TRAILING|BOTH] [x] FROM s) / TRIM(s)
    if (!strcasecmp(w, "SUBSTRING") || !strcasecmp(w, "SUBSTR") || !strcasecmp(w, "MID")) return sf_substring(ps, t, w, call);   // SUBSTRING(s FROM a [FOR b])
    // OVERLAY(s PLACING r FROM n [FOR m]) (standard)
    if (!strcasecmp(w, "OVERLAY") && next_is(ps, 1, TOK_LPAREN)) return sf_overlay(ps, t, w, call);
    // STRING_AGG(e, sep [ORDER BY ...]) (PostgreSQL / SQL Server) e LISTAGG(e [, sep]) [WITHIN GROUP (ORDER BY ...)]
    // (standard, Oracle): come GROUP_CONCAT
    if (!strcasecmp(w, "STRING_AGG") || !strcasecmp(w, "LISTAGG")) return sf_string_agg(ps, t, w, call);
    if (!strcasecmp(w, "GROUP_CONCAT")) return sf_group_concat(ps, t, w, call);   // GROUP_CONCAT([DISTINCT] e, ... [ORDER BY ...] [SEPARATOR 's'])
    return NULL;
}

ASTExpr* parse_primary(ParserState* ps) {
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
            if (e && !(e->str_val = sv_strdup(t.text))) { ast_expr_free(e); e = NULL; parse_fail(ps, "Out of memory", t); }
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
        case TOK_ROW:                                            // ROW(a, b, ...) di MySQL: come (a, b, ...)
            if (!next_is(ps, 1, TOK_LPAREN) || query_starts(ps, 2)) break;
            consume(ps);
            /* fall through */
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
    return b->off == a->end;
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

// confronto, anche fra valori di riga: (a, b) = (x, y) -> a = x AND b = y; <> -> NOT (...); < <= > >= in ordine
// lessicografico: (a, b) < (x, y) -> a < x OR (a = x AND b < y), con i NULL di MySQL (P4.31)
static ASTExpr* row_or_binary(ParserState* ps, OpType op, ASTExpr* l, ASTExpr* r) {
    if (!l || !r || (!is_row(l) && !is_row(r))) return new_binary(op, l, r);
    if (is_row(l) && r->type == EXPR_SUBQUERY && r->subkind == SUBQ_SCALAR && !r->left && (op == OP_EQ || op == OP_NEQ)) {
        // shortcut: (a, b) = (SELECT ...) diventa IN (SELECT ...), senza l'errore di MySQL se la sottoquery dà più righe
        r->subkind = op == OP_EQ ? SUBQ_ANY : SUBQ_ALL;
        r->op = op;
        r->left = l;
        r->depth = 1 + l->depth;
        return r;
    }
    if (!is_row(l) || !is_row(r) || l->nargs != r->nargs) {
        parse_fail(ps, "Row values can be compared only with a row of the same number of values (or IN)", peek(ps));
        ast_expr_free(l); ast_expr_free(r);
        return NULL;
    }
    ASTExpr* acc = NULL;
    if (op == OP_EQ || op == OP_NEQ) {
        for (int i = 0; i < l->nargs; i++) {
            ASTExpr* eq = new_binary(OP_EQ, l->args[i], r->args[i]);
            l->args[i] = r->args[i] = NULL;
            acc = acc ? new_binary(OP_AND, acc, eq) : eq;
        }
    } else {
        // dall'ultima colonna: acc = l_i <stretto> r_i OR (l_i = r_i AND acc); l'ultima usa l'operatore scritto
        OpType strict = op == OP_LE ? OP_LT : op == OP_GE ? OP_GT : op;
        for (int i = l->nargs - 1; i >= 0; i--) {
            if (!acc) { acc = new_binary(op, l->args[i], r->args[i]); l->args[i] = r->args[i] = NULL; continue; }
            ASTExpr* eq = new_binary(OP_EQ, ast_expr_clone(l->args[i]), ast_expr_clone(r->args[i]));
            ASTExpr* lt = new_binary(strict, l->args[i], r->args[i]);
            l->args[i] = r->args[i] = NULL;
            acc = new_binary(OP_OR, lt, new_binary(OP_AND, eq, acc));
        }
    }
    ast_expr_free(l); ast_expr_free(r);
    return depth_check(ps, op == OP_NEQ ? new_unary(OP_NOT, acc) : acc);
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
    if (ident_is(ps, "SOUNDS") && next_is(ps, 1, TOK_LIKE)) {     // a SOUNDS LIKE b = SOUNDEX(a) = SOUNDEX(b)
        consume(ps); consume(ps);
        ASTExpr* r = parse_bitor(ps);
        if (!r) { ast_expr_free(left); return NULL; }
        return depth_check(ps, new_binary(OP_EQ, json_call("SOUNDEX", left, NULL), json_call("SOUNDEX", r, NULL)));
    }
    if (ident_is(ps, "MEMBER") && peek2_ident(ps, "OF")) {        // v MEMBER OF (arr) = JSON_OVERLAPS(arr, JSON_ARRAY(v))
        consume(ps); consume(ps);
        ASTExpr* arr = parse_bitor(ps);
        if (!arr) { ast_expr_free(left); return NULL; }
        return op_call(ps, "JSON_OVERLAPS", arr, json_call("JSON_ARRAY", left, NULL));
    }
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

ASTExpr* parse_expr(ParserState* ps) {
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


