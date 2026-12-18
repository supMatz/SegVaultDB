/*
SCOPO: trigger, procedure, funzioni dell'utente ed eventi: corpi BEGIN ... END, IF / CASE / LOOP / WHILE, DECLARE, handler.
       Diviso da parser.c (CR-M6); tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"

// ── trigger ──

bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap);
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

ASTNode* parse_statement(ParserState* ps);
static TrigStmt* parse_trig_stmt(ParserState* ps);
bool stmt_take_quals(ParserState* ps, ASTNode* stmt);
char* text_dup(ParserState* ps, int from, int to);

// istruzioni fino a una delle parole di chiusura (END, ELSE, ELSEIF), ciascuna seguita da ';'
static void parse_trig_list(ParserState* ps, TrigStmt*** v, int* n) {
    while (ps->result->success) {
        Token t = peek(ps);
        if (t.type == TOK_EOF) { parse_fail(ps, "Expected END to close the BEGIN ... END block", t); return; }
        if (t.type == TOK_END || t.type == TOK_ELSE || ident_is(ps, "ELSEIF") || ident_is(ps, "UNTIL") || t.type == TOK_WHEN) return;
        if (t.type == TOK_SEMICOLON) { consume(ps); continue; }
        TrigStmt* st = parse_trig_stmt(ps);
        if (!st) return;
        if (!trig_push(ps, v, n, st)) return;
        if (!match(ps, TOK_SEMICOLON) && peek(ps).type != TOK_END) { parse_fail(ps, "Expected ';' after the statement in the BEGIN ... END block", peek(ps)); return; }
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
    char (*nn)[SV_MAX_NAME_LEN] = sv_realloc(t->names, sizeof(*t->names) * (size_t)(t->nnames + 1));
    if (!nn) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    t->names = nn;
    copy_text(ps, t->names[t->nnames++], SV_MAX_NAME_LEN, name);
    return true;
}

// nome di una variabile (anche @x) o NEW.colonna come destinazione di SET / INTO / FETCH
bool parse_target(ParserState* ps, char* out, size_t n) {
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

// GET [CURRENT | STACKED] DIAGNOSTICS v = NUMBER | ROW_COUNT [, ...]
//   | GET [CURRENT | STACKED] DIAGNOSTICS CONDITION n v = MESSAGE_TEXT | MYSQL_ERRNO | RETURNED_SQLSTATE [, ...]
static TrigStmt* parse_diag(ParserState* ps) {
    static const char* const stmt_items[] = { "NUMBER", "ROW_COUNT", NULL };
    static const char* const cond_items[] = { "MESSAGE_TEXT", "MYSQL_ERRNO", "RETURNED_SQLSTATE", NULL };
    consume(ps);
    if (word_is(ps, "CURRENT") || word_is(ps, "STACKED")) consume(ps);
    if (!word_is(ps, "DIAGNOSTICS")) { parse_fail(ps, "Expected DIAGNOSTICS after GET", peek(ps)); return NULL; }
    consume(ps);
    TrigStmt* t = trig_new(ps, TS_DIAG);
    if (!t) return NULL;
    if (word_is(ps, "CONDITION")) {
        consume(ps);
        t->cond = parse_expr(ps);
        if (!t->cond) { trig_stmt_free(t); return NULL; }
    }
    const char* const* items = t->cond ? cond_items : stmt_items;
    do {
        char nm[SV_MAX_NAME_LEN];
        if (!parse_target(ps, nm, sizeof(nm)) || !trig_add_name(ps, t, nm)) { trig_stmt_free(t); return NULL; }
        if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '=' in GET DIAGNOSTICS", peek(ps)); trig_stmt_free(t); return NULL; }
        int k = 0;
        while (items[k] && !word_is(ps, items[k])) k++;
        if (!items[k]) {
            parse_fail(ps, t->cond ? "Expected MESSAGE_TEXT, MYSQL_ERRNO or RETURNED_SQLSTATE" : "Expected NUMBER or ROW_COUNT", peek(ps));
            trig_stmt_free(t);
            return NULL;
        }
        consume(ps);
        char (*nc)[16] = sv_realloc(t->conds, sizeof(*t->conds) * (size_t)(t->nconds + 1));
        if (!nc) { parse_fail(ps, "Out of memory", peek(ps)); trig_stmt_free(t); return NULL; }
        t->conds = nc;
        sv_strlcpy(t->conds[t->nconds++], 16, items[k]);
    } while (match(ps, TOK_COMMA));
    return t;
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
    char label[SV_MAX_NAME_LEN] = "";
    if (peek(ps).type == TOK_IDENTIFIER && next_is(ps, 1, TOK_COLON)) {
        copy_text(ps, label, sizeof(label), consume(ps).text);
        consume(ps);
    }
    if (peek(ps).type == TOK_BEGIN) {
        consume(ps);
        if (ident_is(ps, "WORK") || peek(ps).type == TOK_TRANSACTION) { parse_fail(ps, "Use START TRANSACTION inside a routine: BEGIN opens a block", peek(ps)); return NULL; }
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
            char nm[SV_MAX_NAME_LEN];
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
    if (ident_is(ps, "GET")) return parse_diag(ps);
    TrigStmt* t = sv_calloc(1, sizeof(TrigStmt));
    if (!t) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    if (peek(ps).type == TOK_SET) {
        // SET v = espr [, @x = espr, NEW.c = espr ...]
        consume(ps);
        t->kind = TS_ASSIGN;
        do {
            char nm[SV_MAX_NAME_LEN];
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
    // SQL dinamico: il testo si rilegge a ogni esecuzione (routine_dyn), come al primo livello
    if (ident_is(ps, "PREPARE") || ident_is(ps, "EXECUTE") || ident_is(ps, "DEALLOCATE") ||
        (k.type == TOK_DROP && peek2_ident(ps, "PREPARE"))) {
        int from = ps->pos;
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        char buf[4096];
        t->kind = TS_DYN;
        if (!tokens_text(ps, from, ps->pos, buf, sizeof(buf))) { parse_fail(ps, "Statement is too long", k); free(t); return NULL; }
        t->expr = new_expr(EXPR_STRING);
        if (t->expr) t->expr->str_val = sv_strdup(buf);
        if (!t->expr || !t->expr->str_val) { parse_fail(ps, "Out of memory", k); trig_stmt_free(t); return NULL; }
        return t;
    }
    // CREATE / DROP TEMPORARY TABLE, e DROP TABLE (solo delle tabelle TEMPORARY: controllato all'esecuzione)
    bool temp_ddl = ((k.type == TOK_CREATE || k.type == TOK_DROP) && next_is(ps, 1, TOK_IDENTIFIER) &&
                     !strcasecmp(ps->tokens->tokens[ps->pos + 1].text, "TEMPORARY")) ||
                    (k.type == TOK_DROP && next_is(ps, 1, TOK_TABLE));
    if (k.type != TOK_INSERT && k.type != TOK_UPDATE && k.type != TOK_DELETE && !query_starts(ps, 0) && !ident_is(ps, "CALL") &&
        !ident_is(ps, "REPLACE") && !temp_ddl && k.type != TOK_TRUNCATE && k.type != TOK_COMMIT && k.type != TOK_ROLLBACK &&
        k.type != TOK_SAVEPOINT && !(ident_is(ps, "START") && next_is(ps, 1, TOK_TRANSACTION)) &&
        !(ident_is(ps, "RELEASE") && next_is(ps, 1, TOK_SAVEPOINT))) {
        parse_fail(ps, "A routine can contain SELECT [INTO], INSERT, UPDATE, DELETE, CALL, DECLARE, SET, IF, CASE, WHILE, "
                       "REPEAT, LOOP, LEAVE, ITERATE, RETURN, cursors, handlers, SIGNAL, CREATE / DROP TEMPORARY TABLE and transactions", k);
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
void parse_trigger_rest(ParserState* ps, TrigProgram* p) {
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

void parse_event(ParserState* ps, ASTNode* n, int op) {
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
            bool neg = match(ps, TOK_NOT);
            if (!word_is(ps, "PRESERVE")) { parse_fail(ps, "Expected ON COMPLETION [NOT] PRESERVE", peek(ps)); return; }
            consume(ps);
            n->event.preserve = neg ? 0 : 1;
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

ASTNode* parse_create_procedure(ParserState* ps, ASTNode* n, bool is_function) {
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


