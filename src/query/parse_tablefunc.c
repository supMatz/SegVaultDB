/*
SCOPO: funzioni tabella nel FROM: JSON_TABLE(...) e GENERATE_SERIES(...), anche come JOIN laterale. Diviso da
       parser.c (CR-M6); tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"

bool tf_here(ParserState* ps) {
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
TableFunc* parse_table_func(ParserState* ps, char* alias, size_t acap) {
    TableFunc* t = sv_calloc(1, sizeof(TableFunc));
    if (!t) { parse_fail(ps, "Out of memory", peek(ps)); return NULL; }
    Token fn = consume(ps);
    for (int i = 0; i < 31 && fn.text[i]; i++) t->func[i] = (char)toupper((unsigned char)fn.text[i]);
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
    char a[SV_MAX_NAME_LEN] = "";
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

void tf_free(TableFunc* t) {
    if (!t) return;
    for (int i = 0; i < t->nargs; i++) ast_expr_free(t->args[i]);
    free(t->cols);
    free(t->colnames);
    free(t);
}
