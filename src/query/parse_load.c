/*
SCOPO: LOAD DATA [LOCAL] INFILE (P4.6) e MERGE INTO. Diviso da parser.c (CR-M6); tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"

// P4.6: LOAD DATA [LOW_PRIORITY | CONCURRENT] [LOCAL] INFILE 'file' [REPLACE | IGNORE] INTO TABLE t
//         [CHARACTER SET x] [FIELDS TERMINATED BY 's' [[OPTIONALLY] ENCLOSED BY 'c'] [ESCAPED BY 'c']]
//         [LINES [STARTING BY 's'] [TERMINATED BY 's']] [IGNORE n LINES] [(colonne)] [SET colonna = espressione, ...]
static bool load_set_str(ParserState* ps, char** dst, Token t) {
    char* s = sv_strdup(t.text ? t.text : "");
    if (!s) { parse_fail(ps, "Out of memory", t); return false; }
    free(*dst);
    *dst = s;
    return true;
}

static bool load_push_col(ParserState* ps, ASTNode* n, Token c) {
    if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return false; }
    int k = n->load_stmt.num_cols;
    if (k >= SV_MAX_COLUMNS) {
        char m[64]; snprintf(m, sizeof(m), "Too many columns in LOAD DATA (max %d)", SV_MAX_COLUMNS);
        parse_fail(ps, m, c);
        return false;
    }
    if (k >= n->load_stmt.cap_cols) {
        int nc = n->load_stmt.cap_cols ? n->load_stmt.cap_cols * 2 : 16;
        char (*v)[SV_MAX_NAME_LEN] = sv_realloc(n->load_stmt.columns, sizeof(*v) * (size_t)nc);
        if (!v) { parse_fail(ps, "Out of memory", c); return false; }
        n->load_stmt.columns = v;
        n->load_stmt.cap_cols = nc;
    }
    copy_text(ps, n->load_stmt.columns[k], sizeof(n->load_stmt.columns[k]), c.text);
    n->load_stmt.num_cols++;
    return true;
}

static bool load_push_set(ParserState* ps, ASTNode* n, Token c, ASTExpr* v) {
    int k = n->load_stmt.num_sets;
    if (k >= SV_MAX_SETS) {
        char m[64]; snprintf(m, sizeof(m), "Too many columns in LOAD DATA SET (max %d)", SV_MAX_SETS);
        parse_fail(ps, m, c);
        ast_expr_free(v);
        return false;
    }
    if (k >= n->load_stmt.cap_sets) {
        int nc = n->load_stmt.cap_sets ? n->load_stmt.cap_sets * 2 : 16;
        ASTExpr** ne = sv_realloc(n->load_stmt.set_exprs, sizeof(*ne) * (size_t)nc);
        if (!ne) { parse_fail(ps, "Out of memory", c); ast_expr_free(v); return false; }
        n->load_stmt.set_exprs = ne;
        char (*nc2)[SV_MAX_NAME_LEN] = sv_realloc(n->load_stmt.set_cols, sizeof(*nc2) * (size_t)nc);
        if (!nc2) { parse_fail(ps, "Out of memory", c); ast_expr_free(v); return false; }
        n->load_stmt.set_cols = nc2;
        n->load_stmt.cap_sets = nc;
    }
    copy_text(ps, n->load_stmt.set_cols[k], sizeof(n->load_stmt.set_cols[k]), c.text);
    n->load_stmt.set_exprs[k] = v;
    n->load_stmt.num_sets++;
    return true;
}

// una stringa di terminatore / enclosure (le sequenze \\t, \\n, \\\\ sono già sciolte dal lexer)
static bool load_term(ParserState* ps, char** dst, const char* what) {
    Token s = consume(ps);
    if (s.type != TOK_STRING) {
        char m[120]; snprintf(m, sizeof(m), "Expected a string after %s", what);
        parse_fail(ps, m, s);
        return false;
    }
    return load_set_str(ps, dst, s);
}

ASTNode* ps_load_data(ParserState* ps, ASTNode* n) {
    consume(ps);                                             // LOAD
    consume(ps);                                             // DATA
    n->type = NODE_LOAD_DATA;
    n->load_stmt.mode = INS_NORMAL;
    Token none = { .text = "" };
    if (!load_set_str(ps, &n->load_stmt.fields_term, (Token){ .text = "\t" }) ||
        !load_set_str(ps, &n->load_stmt.fields_esc, (Token){ .text = "\\" }) ||
        !load_set_str(ps, &n->load_stmt.lines_term, (Token){ .text = "\n" }) ||
        !load_set_str(ps, &n->load_stmt.lines_start, none)) return n;
    while (ident_is(ps, "LOW_PRIORITY") || ident_is(ps, "CONCURRENT") || ident_is(ps, "HIGH_PRIORITY")) consume(ps);
    if (ident_is(ps, "LOCAL")) { consume(ps); n->load_stmt.local = true; }
    if (!ident_is(ps, "INFILE")) { parse_fail(ps, "Expected INFILE after LOAD DATA", peek(ps)); return n; }
    consume(ps);
    Token f = consume(ps);
    if (f.type != TOK_STRING || !f.text[0]) { parse_fail(ps, "Expected the input file name as a string", f); return n; }
    if (!load_set_str(ps, &n->load_stmt.path, f)) return n;
    if (ident_is(ps, "REPLACE")) { consume(ps); n->load_stmt.mode = INS_REPLACE; }
    else if (ident_is(ps, "IGNORE")) { consume(ps); n->load_stmt.mode = INS_IGNORE; }
    if (peek(ps).type == TOK_INTO) consume(ps);
    if (peek(ps).type != TOK_TABLE) { parse_fail(ps, "Expected TABLE after LOAD DATA ... INFILE", peek(ps)); return n; }
    consume(ps);
    Token tn = table_tok(ps);
    if (tn.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name after INTO TABLE", tn); return n; }
    copy_text(ps, n->load_stmt.table_name, sizeof(n->load_stmt.table_name), tn.text);

    // clausole, in qualunque ordine (MySQL: FIELDS / LINES / IGNORE n LINES / colonne / SET)
    while (ps->result->success) {
        if (ident_is(ps, "CHARACTER")) {
            consume(ps);
            if (!word_is(ps, "SET")) { parse_fail(ps, "Expected SET after CHARACTER", peek(ps)); break; }
            consume(ps);
            Token cs = consume(ps);
            if (cs.type != TOK_IDENTIFIER && cs.type != TOK_STRING) { parse_fail(ps, "Expected a character set name", cs); break; }
            if (!load_set_str(ps, &n->load_stmt.charset, cs)) break;
            if (ident_is(ps, "COLLATE")) { consume(ps); consume(ps); }   // la collation non cambia i byte letti
        } else if (ident_is(ps, "FIELDS") || ident_is(ps, "COLUMNS")) {
            consume(ps);
            bool any = false;
            while (ps->result->success && (ident_is(ps, "TERMINATED") || ident_is(ps, "OPTIONALLY") ||
                                           ident_is(ps, "ENCLOSED") || ident_is(ps, "ESCAPED"))) {
                bool opt = false;
                if (ident_is(ps, "OPTIONALLY")) {
                    consume(ps);
                    opt = true;
                    if (!ident_is(ps, "ENCLOSED")) { parse_fail(ps, "OPTIONALLY must be followed by ENCLOSED BY", peek(ps)); break; }
                }
                if (ident_is(ps, "TERMINATED")) {
                    consume(ps);
                    if (!word_is(ps, "BY")) { parse_fail(ps, "Expected BY after FIELDS TERMINATED", peek(ps)); break; }
                    consume(ps);
                    if (!load_term(ps, &n->load_stmt.fields_term, "FIELDS TERMINATED BY")) break;
                    if (!n->load_stmt.fields_term[0]) { parse_fail(ps, "FIELDS TERMINATED BY '' is not supported", peek(ps)); break; }
                } else if (ident_is(ps, "ENCLOSED")) {
                    consume(ps);
                    if (!word_is(ps, "BY")) { parse_fail(ps, "Expected BY after ENCLOSED", peek(ps)); break; }
                    consume(ps);
                    if (!load_term(ps, &n->load_stmt.fields_encl, "ENCLOSED BY")) break;
                    if (strlen(n->load_stmt.fields_encl) > 1) { parse_fail(ps, "The enclosing character must be one character", peek(ps)); break; }
                } else if (ident_is(ps, "ESCAPED")) {
                    if (opt) { parse_fail(ps, "OPTIONALLY goes with ENCLOSED BY, not ESCAPED BY", peek(ps)); break; }
                    consume(ps);
                    if (!word_is(ps, "BY")) { parse_fail(ps, "Expected BY after ESCAPED", peek(ps)); break; }
                    consume(ps);
                    if (!load_term(ps, &n->load_stmt.fields_esc, "ESCAPED BY")) break;
                    if (strlen(n->load_stmt.fields_esc) > 1) { parse_fail(ps, "The escape character must be one character", peek(ps)); break; }
                }
                any = true;
            }
            if (ps->result->success && !any) parse_fail(ps, "Expected TERMINATED BY, ENCLOSED BY or ESCAPED BY after FIELDS", peek(ps));
        } else if (ident_is(ps, "LINES")) {
            consume(ps);
            bool any = false;
            while (ps->result->success && (ident_is(ps, "STARTING") || ident_is(ps, "TERMINATED"))) {
                bool starting = ident_is(ps, "STARTING");
                consume(ps);
                if (!word_is(ps, "BY")) { parse_fail(ps, "Expected BY after LINES STARTING / TERMINATED", peek(ps)); break; }
                consume(ps);
                if (!load_term(ps, starting ? &n->load_stmt.lines_start : &n->load_stmt.lines_term, starting ? "LINES STARTING BY" : "LINES TERMINATED BY")) break;
                any = true;
            }
            if (ps->result->success && !any) parse_fail(ps, "Expected STARTING BY or TERMINATED BY after LINES", peek(ps));
        } else if (ident_is(ps, "IGNORE") && next_is(ps, 1, TOK_INTEGER)) {
            consume(ps);
            Token num = consume(ps);
            n->load_stmt.ignore_lines = strtoll(num.text ? num.text : "0", NULL, 10);
            if (n->load_stmt.ignore_lines < 0) n->load_stmt.ignore_lines = 0;
            if (!ident_is(ps, "LINES")) { parse_fail(ps, "Expected LINES after IGNORE n", peek(ps)); break; }
            consume(ps);
        } else if (peek(ps).type == TOK_LPAREN) {
            consume(ps);
            do {
                Token c = consume(ps);
                if (c.type == TOK_RPAREN && n->load_stmt.num_cols == 0) break;   // "()" = tutte le colonne
                if (!load_push_col(ps, n, c)) break;
            } while (ps->result->success && match(ps, TOK_COMMA));
            if (ps->result->success && !match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the column list", peek(ps));
        } else if (peek(ps).type == TOK_SET) {
            consume(ps);
            do {
                Token c = consume(ps);
                if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name in SET", c); break; }
                if (!match(ps, TOK_EQ)) { parse_fail(ps, "Expected '=' in SET", peek(ps)); break; }
                ASTExpr* v = parse_expr(ps);
                if (!v) break;
                if (!load_push_set(ps, n, c, v)) break;
            } while (ps->result->success && match(ps, TOK_COMMA));
        } else {
            break;
        }
    }
    if (ps->result->success && ident_is(ps, "PARTITION")) {
        parse_fail(ps, "PARTITION is not supported in LOAD DATA", peek(ps));
    }
    return n;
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
    char (*c)[SV_MAX_NAME_LEN] = sv_realloc(w->cols, sizeof(*c) * (size_t)nc);
    if (c) w->cols = c;
    char** v = c ? sv_realloc(w->vals, sizeof(char*) * (size_t)nc) : NULL;
    if (!v) { parse_fail(ps, "Out of memory", peek(ps)); return false; }
    w->vals = v;
    w->cap = nc;
    return true;
}

void parse_merge(ParserState* ps, ASTNode* n) {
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
    char sa[SV_MAX_NAME_LEN] = "";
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
                copy_text(ps, w->cols[w->n], SV_MAX_NAME_LEN, c.text);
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
                    copy_text(ps, w->cols[k++], SV_MAX_NAME_LEN, c.text);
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
