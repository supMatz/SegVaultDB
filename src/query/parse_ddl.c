/*
SCOPO: DDL: vincoli, tipi, definizioni di colonna, CREATE TABLE, viste, SHOW di MySQL, operazioni di ALTER TABLE.
       Diviso da parser.c (CR-M6); tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"
bool executor_mysql_mode(void);

// ── DDL: vincoli, tipi, colonne, CREATE TABLE, viste, SHOW, ALTER ──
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

bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap) {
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
        } else if (t->type == TOK_IDENTIFIER && ident_needs_quotes(t->text)) {
            size_t k = 0;
            piece[k++] = '`';
            for (const char* q = t->text; *q && k < sizeof(piece) - 3; q++) {
                if (*q == '`') piece[k++] = '`';
                piece[k++] = *q;
            }
            piece[k++] = '`';
            piece[k] = '\0';
        } else {
            sv_strlcpy(piece, sizeof(piece), t->text);
        }
        size_t pl = strlen(piece);
        bool tight = t->type == TOK_DOT || t->type == TOK_RPAREN || t->type == TOK_COMMA || t->type == TOK_SEMICOLON ||
                     // -> e ->> restano attaccati: staccati non si riparsano (indici funzionali, colonne calcolate, viste)
                     (i > from && (t->type == TOK_GT || t->type == TOK_SHR) && ps->tokens->tokens[i - 1].type == TOK_MINUS) ||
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

// '(' nome {, nome} ')'. Con expr_ok una parte può essere un'espressione tra parentesi (indice funzionale di MySQL 8,
// P4.26): il nome diventa FUNC_KEY_MARK seguito dal testo dell'espressione, che l'executor trasforma in colonna nascosta
static int name_list(ParserState* ps, char names[][SV_MAX_NAME_LEN], int max, bool expr_ok) {
    int n = 0;
    if (!match(ps, TOK_LPAREN)) { parse_fail(ps, "Expected '(' before the column list", peek(ps)); return 0; }
    do {
        if (n >= max) { char m[60]; snprintf(m, sizeof(m), "Too many columns in the key (max %d)", max); parse_fail(ps, m, peek(ps)); return n; }
        if (peek(ps).type == TOK_LPAREN) {
            if (!expr_ok) { parse_fail(ps, "Functional key parts are only supported in plain indexes (KEY / INDEX)", peek(ps)); return n; }
            consume(ps);
            int st = ps->pos;
            ASTExpr* e = parse_expr(ps);
            if (!e) return n;
            ast_expr_free(e);
            int en = ps->pos;
            if (!match(ps, TOK_RPAREN)) { parse_fail(ps, "Expected ')' after the expression of the key part", peek(ps)); return n; }
            names[n][0] = FUNC_KEY_MARK;
            // shortcut: espressione al più 191 caratteri (sta nel nome della parte), basta per gli indici funzionali reali
            if (!tokens_text(ps, st, en, names[n] + 1, SV_MAX_NAME_LEN - 1)) { parse_fail(ps, "Functional key part is too long (max 191 characters)", peek(ps)); return n; }
            n++;
            for (int i = st; i < en; i++) {                       // CAST(... AS tipo ARRAY): il tipo lo prende sf_cast
                Token x = ps->tokens->tokens[i];
                if (x.type == TOK_IDENTIFIER && x.text && !strcasecmp(x.text, "ARRAY")) { parse_fail(ps, "Multi-valued indexes (CAST ... AS ... ARRAY) are not supported", x); return n; }
            }
            if (peek(ps).type == TOK_ASC || peek(ps).type == TOK_DESC) consume(ps);
            continue;
        }
        Token c = consume(ps);
        if (c.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a column name", c); return n; }
        copy_text(ps, names[n++], SV_MAX_NAME_LEN, c.text);
        // MySQL: prefisso dell'indice col(191) e direzione
        if (peek(ps).type == TOK_LPAREN && next_is(ps, 1, TOK_INTEGER) && next_is(ps, 2, TOK_RPAREN)) { consume(ps); consume(ps); consume(ps); }
        if (peek(ps).type == TOK_ASC || peek(ps).type == TOK_DESC) consume(ps);
    } while (match(ps, TOK_COMMA));
    if (!match(ps, TOK_RPAREN)) parse_fail(ps, "Expected ')' after the column list", peek(ps));
    return n;
}

static int parse_name_list(ParserState* ps, char names[][SV_MAX_NAME_LEN], int max) { return name_list(ps, names, max, false); }
int parse_key_list(ParserState* ps, char names[][SV_MAX_NAME_LEN], int max) { return name_list(ps, names, max, true); }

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

// USING BTREE | HASH e altre opzioni d'indice di MySQL (KEY_BLOCK_SIZE = n, COMMENT 'x', [IN]VISIBLE);
// invisible NULL: [IN]VISIBLE accettato e ignorato (vincoli PRIMARY KEY / UNIQUE)
void parse_index_opts(ParserState* ps, bool* invisible) {
    for (;;) {
        if (ident_is(ps, "USING")) { consume(ps); consume(ps); continue; }
        if (ident_is(ps, "KEY_BLOCK_SIZE")) { consume(ps); match(ps, TOK_EQ); consume(ps); continue; }
        if (ident_is(ps, "COMMENT") && next_is(ps, 1, TOK_STRING)) { consume(ps); consume(ps); continue; }
        if (ident_is(ps, "VISIBLE") || ident_is(ps, "INVISIBLE")) {
            if (invisible) *invisible = ident_is(ps, "INVISIBLE");
            consume(ps);
            continue;
        }
        return;
    }
}

// vincolo di tabella (dopo l'eventuale CONSTRAINT nome); false se non è un vincolo
static bool parse_table_constraint(ParserState* ps, ConstraintDef* c) {
    if (ident_is(ps, "PRIMARY")) {
        consume(ps);
        expect(ps, TOK_KEY);
        c->kind = CONS_PRIMARY;
        parse_index_opts(ps, NULL);
        c->ncols = parse_name_list(ps, c->cols, SV_MAX_KEY_COLS);
        parse_index_opts(ps, NULL);
    } else if (ident_is(ps, "UNIQUE")) {
        consume(ps);
        if (peek(ps).type == TOK_KEY || peek(ps).type == TOK_INDEX) consume(ps);
        if (peek(ps).type == TOK_IDENTIFIER && !ident_is(ps, "USING")) {           // UNIQUE KEY nome (colonne)
            Token nm = consume(ps);
            if (!c->name[0]) copy_text(ps, c->name, sizeof(c->name), nm.text);
        }
        c->kind = CONS_UNIQUE;
        parse_index_opts(ps, NULL);
        c->ncols = parse_name_list(ps, c->cols, SV_MAX_KEY_COLS);
        parse_index_opts(ps, NULL);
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
bool parse_type_spec(ParserState* ps, ColumnDef* cd) {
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
        { "text", "TEXT" }, { "tinytext", "TEXT" }, { "mediumtext", "TEXT" }, { "longtext", "TEXT" }, { "json", "TEXT" }, { "vector", "TEXT" },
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
    if (ident_is(ps, "STORED") || ident_is(ps, "PERSISTENT")) consume(ps);
    else { if (ident_is(ps, "VIRTUAL")) consume(ps); cd->flags |= COLF_VIRTUAL; }
    return true;
}

// collation predefinita di un set di caratteri di MySQL (CHARSET x senza COLLATE)
static void charset_default_collation(const char* cs, char* out, size_t n) {
    if (!cs || !cs[0]) { out[0] = '\0'; return; }
    if (!strncasecmp(cs, "utf8mb4", 7)) snprintf(out, n, "utf8mb4_general_ci");
    else if (!strncasecmp(cs, "utf8", 4)) snprintf(out, n, "utf8mb3_general_ci");
    else if (!strcasecmp(cs, "latin1")) snprintf(out, n, "latin1_swedish_ci");
    else if (!strcasecmp(cs, "binary")) snprintf(out, n, "binary");
    else snprintf(out, n, "%.24s_general_ci", cs);
    for (char* q = out; *q; q++) *q = (char)tolower((unsigned char)*q);
}

// CHARACTER SET x / CHARSET x / COLLATE y di una colonna (CREATE TABLE, MODIFY, CHANGE): COLLATE ..._ci -> COLF_CI,
// le altre (_bin, _cs, binary) -> COLF_BIN. Un CHARACTER SET senza COLLATE prende la collation predefinita del set,
// _ci per tutti tranne binary, come in MySQL (un COLLATE che segue prevale)
static void parse_col_collation(ParserState* ps, uint8_t* flags) {
    bool cs = ident_is(ps, "CHARACTER") || ident_is(ps, "CHARSET");
    bool chr = ident_is(ps, "CHARACTER");
    consume(ps);
    if (chr && ident_is(ps, "SET")) consume(ps);
    else if (chr && peek(ps).type == TOK_SET) consume(ps);
    match(ps, TOK_EQ);
    Token cv = consume(ps);
    if (cv.type != TOK_IDENTIFIER && cv.type != TOK_STRING) return;
    if (cs) {
        if (*flags & (COLF_CI | COLF_BIN)) return;              // COLLATE già dato
        *flags |= strcasecmp(cv.text, "binary") ? COLF_CI : COLF_BIN;
        return;
    }
    size_t l = strlen(cv.text);
    *flags &= (uint8_t)~(COLF_CI | COLF_BIN);
    *flags |= l > 3 && !strcasecmp(cv.text + l - 3, "_ci") ? COLF_CI : COLF_BIN;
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
        char ccn[SV_MAX_NAME_LEN] = "";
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
                sv_strlcpy(c->cols[0], sizeof(c->cols[0]), cd->name);
            }
        } else if (ident_is(ps, "UNIQUE")) {
            consume(ps);
            if (peek(ps).type == TOK_KEY) consume(ps);               // UNIQUE KEY
            ConstraintDef* c = new_cons(ps, n);
            if (!c) return;
            memcpy(c->name, ccn, sizeof(c->name));
            c->kind = CONS_UNIQUE; c->ncols = 1;
            sv_strlcpy(c->cols[0], sizeof(c->cols[0]), cd->name);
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
            parse_col_collation(ps, &cd->flags);
        } else if (ident_is(ps, "UNSIGNED") || ident_is(ps, "SIGNED") || ident_is(ps, "ZEROFILL") ||
                   ident_is(ps, "VISIBLE") || ident_is(ps, "INVISIBLE")) {
            if (ident_is(ps, "UNSIGNED")) cd->flags |= COLF_UNSIGNED;
            consume(ps);
        } else if (ident_is(ps, "COLUMN_FORMAT") || ident_is(ps, "STORAGE") ||
                   (ident_is(ps, "SRID") && next_is(ps, 1, TOK_INTEGER))) {   // MySQL: col GEOMETRY SRID 4326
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
            sv_strlcpy(c->cols[0], sizeof(c->cols[0]), cd->name);
            parse_references(ps, c);
        } else {
            break;
        }
    }
}

void parse_create_table(ParserState* ps, ASTNode* n) {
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
    if (peek(ps).type == TOK_AS || query_starts_p(ps, 0)) {        // CREATE TABLE t [AS] SELECT ...: colonne e righe del risultato
        match(ps, TOK_AS);
        if (!query_starts_p(ps, 0)) { parse_fail(ps, "Expected SELECT after AS", peek(ps)); return; }
        n->create_table.as_select = parse_query(ps);
        return;
    }
    if (!expect(ps, TOK_LPAREN)) return;
    do {
        if (!ps->result->success) return;
        // vincolo di tabella
        char cname[SV_MAX_NAME_LEN] = "";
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
            parse_index_opts(ps, &k->invisible);
            k->ncols = parse_key_list(ps, k->cols, SV_MAX_KEY_COLS);
            parse_index_opts(ps, &k->invisible);
            k->fulltext = fulltext ? 1 : spatial ? 2 : 0;    // SPATIAL: R-tree in memoria (spatial_index.c)
            if (!ps->result->success) return;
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
        if (!strcasecmp(opt, "PARTITION")) {
            // P4.25: PARTITION BY ... [PARTITIONS n] [SUBPARTITION ...] [(PARTITION ..., ...)] chiude l'istruzione
            // (mysqldump lo scrive in /*!50100 ... */): righe in un solo heap, avviso a CREATE TABLE
            if (!ident_is(ps, "BY") && peek(ps).type != TOK_BY) { parse_fail(ps, "Expected BY after PARTITION", peek(ps)); return; }
            int depth = 0;
            while (peek(ps).type != TOK_EOF && (depth > 0 || peek(ps).type != TOK_SEMICOLON)) {
                Token k = consume(ps);
                if (k.type == TOK_LPAREN) depth++;
                else if (k.type == TOK_RPAREN && --depth < 0) { parse_fail(ps, "Unbalanced ')' in PARTITION BY", k); return; }
            }
            if (depth) { parse_fail(ps, "Expected ')' in PARTITION BY", peek(ps)); return; }
            n->create_table.partitioned = true;
            return;
        }
        match(ps, TOK_EQ);
        Token v = consume(ps);
        if (v.type == TOK_EOF || v.type == TOK_SEMICOLON) { parse_fail(ps, "Expected a value for the table option", v); return; }
        if (!strcasecmp(opt, "COMMENT")) copy_text(ps, n->create_table.comment, sizeof(n->create_table.comment), v.text);
        else if (!strcasecmp(opt, "COLLATE")) copy_text(ps, n->create_table.collation, sizeof(n->create_table.collation), v.text);
        else if (!strcasecmp(opt, "CHARSET") && !n->create_table.collation[0] && v.text)
            charset_default_collation(v.text, n->create_table.collation, sizeof(n->create_table.collation)); else if (!strcasecmp(opt, "AUTO_INCREMENT") && v.text) n->create_table.auto_increment = atoll(v.text);
        // ENGINE, ROW_FORMAT, STATS_*, KEY_BLOCK_SIZE, ...: accettate e ignorate
    }
}

bool view_option(Token t) {
    return t.type == TOK_IDENTIFIER && t.text &&
           (!strcasecmp(t.text, "ALGORITHM") || !strcasecmp(t.text, "DEFINER") || !strcasecmp(t.text, "SQL"));
}

// nome [(colonne)] AS SELECT ... [WITH [CASCADED | LOCAL] CHECK OPTION]   (dopo CREATE VIEW / ALTER VIEW)
// La definizione è ricostruita dai token (le stringhe tornano fra apici); con le colonne diventa
// WITH nome (colonne) AS (SELECT ...) SELECT * FROM nome
void parse_view_def(ParserState* ps, ASTNode* n) {
    n->type = NODE_CREATE_VIEW;
    Token vn = table_tok(ps);                              // anche db.vista, come per le tabelle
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
    if (!query_starts_p(ps, 0)) { parse_fail(ps, "A view must be defined by a SELECT", peek(ps)); return; }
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
bool peek2_ident(ParserState* ps, const char* w) {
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
    copy_text(ps, table, SV_MAX_NAME_LEN, a.text);
    if (match(ps, TOK_DOT)) {
        Token b = consume(ps);
        if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a table name", b); return false; }
        memcpy(db, table, SV_MAX_NAME_LEN);
        copy_text(ps, table, SV_MAX_NAME_LEN, b.text);
    }
    if (match(ps, TOK_FROM) || match(ps, TOK_IN)) {            // SHOW COLUMNS FROM t FROM db
        Token d = consume(ps);
        if (d.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected a database name", d); return false; }
        copy_text(ps, db, SV_MAX_NAME_LEN, d.text);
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

// SHOW PRIVILEGES: l'elenco statico di MySQL 8 (Adminer lo legge per la pagina dell'utente)
static void show_privileges_sql(char* sql, size_t n) {
    static const char* const rows[][3] = {
        { "Alter", "Tables", "To alter the table" },
        { "Alter routine", "Functions,Procedures", "To alter or drop stored functions/procedures" },
        { "Create", "Databases,Tables,Indexes", "To create new databases and tables" },
        { "Create routine", "Databases", "To use CREATE FUNCTION/PROCEDURE" },
        { "Create role", "Server Admin", "To create new roles" },
        { "Create temporary tables", "Databases", "To use CREATE TEMPORARY TABLE" },
        { "Create view", "Tables", "To create new views" },
        { "Create user", "Server Admin", "To create new users" },
        { "Delete", "Tables", "To delete existing rows" },
        { "Drop", "Databases,Tables", "To drop databases, tables, and views" },
        { "Drop role", "Server Admin", "To drop roles" },
        { "Event", "Server Admin", "To create, alter, drop and execute events" },
        { "Execute", "Functions,Procedures", "To execute stored routines" },
        { "File", "File access on server", "To read and write files on the server" },
        { "Grant option", "Databases,Tables,Functions,Procedures", "To give to other users those privileges you possess" },
        { "Index", "Tables", "To create or drop indexes" },
        { "Insert", "Tables", "To insert data into tables" },
        { "Lock tables", "Databases", "To use LOCK TABLES (together with SELECT privilege)" },
        { "Process", "Server Admin", "To view the plain text of currently executing queries" },
        { "References", "Databases,Tables", "To have references on tables" },
        { "Reload", "Server Admin", "To reload or refresh tables, logs and privileges" },
        { "Select", "Tables", "To retrieve rows from table" },
        { "Show databases", "Server Admin", "To see all databases with SHOW DATABASES" },
        { "Show view", "Tables", "To see views with SHOW CREATE VIEW" },
        { "Shutdown", "Server Admin", "To shut down the server" },
        { "Super", "Server Admin", "To use KILL thread, SET GLOBAL, etc." },
        { "Trigger", "Tables", "To use triggers" },
        { "Update", "Tables", "To update existing rows" },
        { "Usage", "Server Admin", "No privileges - allow connect only" },
    };
    size_t l = 0;
    sql[0] = '\0';
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]) && l < n; i++)
        l += (size_t)snprintf(sql + l, n - l, i ? " UNION ALL SELECT '%s', '%s', '%s'"
                                                : "SELECT '%s' AS `Privilege`, '%s' AS `Context`, '%s' AS `Comment`",
                              rows[i][0], rows[i][1], rows[i][2]);
}

// NULL (posizione invariata) se non è uno dei SHOW di MySQL gestiti così
ASTNode* parse_show_mysql(ParserState* ps) {
    int save = ps->pos;
    bool full = false;
    if (ident_is(ps, "FULL")) { consume(ps); full = true; }
    char db[SV_MAX_NAME_LEN] = "", table[SV_MAX_NAME_LEN] = "", like[400] = "", where[2048] = "", schema[600] = "", sql[6000] = "", tq[600] = "";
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
    } else if ((peek(ps).type == TOK_INDEX && !full) || ident_is(ps, "KEYS") || (ident_is(ps, "INDEXES") && executor_mysql_mode())) {
        // (INDEXES: nel protocollo MySQL come INDEX e KEYS, come lo chiede phpMyAdmin; nella GUI e nell'API il formato
        // di SegVault, con indice costruito e chiavi distinte)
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
        char create[400], cq[900];
        snprintf(create, sizeof(create), "CREATE DATABASE `%s` /*!40100 DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_general_ci */", db);
        sql_quote(cq, sizeof(cq), create);
        snprintf(sql, sizeof(sql), "SELECT SCHEMA_NAME AS `Database`, %s AS `Create Database` FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = %s", cq, schema);
    } else if (!full && ident_is(ps, "RELAYLOG") && peek2_ident(ps, "EVENTS")) {
        // SHOW RELAYLOG EVENTS [IN ...] [FROM n] [LIMIT ...]: non è una replica, nessun evento (SHOW BINARY LOGS,
        // MASTER STATUS e BINLOG EVENTS leggono il log binario: parser.c e show.c, P4.4 fase 3)
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        snprintf(sql, sizeof(sql), "SELECT '' AS `Log_name`, 0 AS `Pos`, '' AS `Event_type`, 0 AS `Server_id`, 0 AS `End_log_pos`, "
                 "'' AS `Info` FROM information_schema.SCHEMATA WHERE 1 = 0");
    } else if (!full && (ident_is(ps, "REPLICA") || ident_is(ps, "SLAVE")) && peek2_ident(ps, "STATUS")) {
        // SHOW REPLICA / SLAVE STATUS [FOR CHANNEL x]: non è una replica, nessuna riga (le colonne principali di MySQL,
        // con i nomi nuovi o vecchi secondo la parola usata)
        bool old = ident_is(ps, "SLAVE");
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        if (old) snprintf(sql, sizeof(sql), "SELECT '' AS `Slave_IO_State`, '' AS `Master_Host`, '' AS `Master_User`, 0 AS `Master_Port`, "
                          "'' AS `Slave_IO_Running`, '' AS `Slave_SQL_Running`, 0 AS `Seconds_Behind_Master` FROM information_schema.SCHEMATA WHERE 1 = 0");
        else snprintf(sql, sizeof(sql), "SELECT '' AS `Replica_IO_State`, '' AS `Source_Host`, '' AS `Source_User`, 0 AS `Source_Port`, "
                      "'' AS `Replica_IO_Running`, '' AS `Replica_SQL_Running`, 0 AS `Seconds_Behind_Source` FROM information_schema.SCHEMATA WHERE 1 = 0");
    } else if (!full && (ident_is(ps, "REPLICAS") || (ident_is(ps, "SLAVE") && peek2_ident(ps, "HOSTS")))) {
        // SHOW REPLICAS / SLAVE HOSTS: nessuna replica collegata
        bool old = ident_is(ps, "SLAVE");
        while (peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) consume(ps);
        snprintf(sql, sizeof(sql), old ? "SELECT 0 AS `Server_id`, '' AS `Host`, 0 AS `Port`, 0 AS `Master_id`, '' AS `Slave_UUID` FROM information_schema.SCHEMATA WHERE 1 = 0"
                                       : "SELECT 0 AS `Server_Id`, '' AS `Host`, 0 AS `Port`, 0 AS `Source_Id`, '' AS `Replica_UUID` FROM information_schema.SCHEMATA WHERE 1 = 0");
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
        char nm[SV_MAX_NAME_LEN], nq[600], rdb[SV_MAX_NAME_LEN] = "", dq[600] = "DATABASE()";
        copy_text(ps, nm, sizeof(nm), d.text);
        if (peek(ps).type == TOK_DOT && next_is(ps, 1, TOK_IDENTIFIER)) {   // db.nome: la routine di quel database
            sv_strlcpy(rdb, sizeof(rdb), nm);
            consume(ps);
            copy_text(ps, nm, sizeof(nm), consume(ps).text);
            sql_quote(dq, sizeof(dq), rdb);
        }
        sql_quote(nq, sizeof(nq), nm);
        snprintf(sql, sizeof(sql),
                 "SELECT ROUTINE_NAME AS `%s`, '' AS `sql_mode`, CONCAT('CREATE %s `', ROUTINE_NAME, '`', SV_DEFINITION) AS `Create %s`, "
                 "'utf8mb4' AS `character_set_client`, 'utf8mb4_general_ci' AS `collation_connection`, 'utf8mb4_general_ci' AS `Database Collation` "
                 "FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = %s AND ROUTINE_TYPE = '%s' AND ROUTINE_NAME = %s",
                 fn ? "Function" : "Procedure", fn ? "FUNCTION" : "PROCEDURE", fn ? "Function" : "Procedure", dq, fn ? "FUNCTION" : "PROCEDURE", nq);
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
    } else if (!full && ident_is(ps, "OPEN") && peek2_ident(ps, "TABLES")) {
        // SHOW OPEN TABLES [FROM db] [LIKE | WHERE] (P4.31): ogni tabella è aperta, nessun lock di tabella
        consume(ps);
        consume(ps);
        if (match(ps, TOK_FROM) || match(ps, TOK_IN)) { Token d = consume(ps); copy_text(ps, db, sizeof(db), d.text); sql_quote(schema, sizeof(schema), db); }
        if (!show_filter(ps, "TABLE_NAME", like, sizeof(like), where, sizeof(where))) return NULL;
        snprintf(sql, sizeof(sql), "SELECT TABLE_SCHEMA AS `Database`, TABLE_NAME AS `Table`, 0 AS `In_use`, 0 AS `Name_locked` "
                 "FROM information_schema.TABLES WHERE TABLE_TYPE = 'BASE TABLE'%s%s%s ORDER BY TABLE_SCHEMA, TABLE_NAME",
                 db[0] ? " AND TABLE_SCHEMA = " : "", db[0] ? schema : "", like);
    } else if (!full && word_is(ps, "ENGINE") && peek2_ident(ps, "INNODB")) {
        // SHOW ENGINE INNODB STATUS | MUTEX (P4.31): una riga con i contatori di SHOW GLOBAL STATUS, che i monitor leggono
        consume(ps);
        consume(ps);
        Token k = consume(ps);
        if (k.type != TOK_IDENTIFIER || (strcasecmp(k.text, "STATUS") && strcasecmp(k.text, "MUTEX"))) { parse_fail(ps, "Expected STATUS or MUTEX", k); return NULL; }
        if (!strcasecmp(k.text, "MUTEX"))
            snprintf(sql, sizeof(sql), "SELECT '' AS `Type`, '' AS `Name`, '' AS `Status` FROM information_schema.SCHEMATA WHERE 1 = 0");
        else
            snprintf(sql, sizeof(sql), "SELECT 'InnoDB' AS `Type`, '' AS `Name`, GROUP_CONCAT(CONCAT(VARIABLE_NAME, ' ', VARIABLE_VALUE) "
                     "SEPARATOR '\n') AS `Status` FROM information_schema.GLOBAL_STATUS");
    } else if (!full && ident_is(ps, "PROFILES")) {
        // SHOW PROFILES (P4.31): la profilazione per query non c'è, nessuna riga
        consume(ps);
        snprintf(sql, sizeof(sql), "SELECT 0 AS `Query_ID`, 0.0 AS `Duration`, '' AS `Query` FROM information_schema.SCHEMATA WHERE 1 = 0");
    } else if (!full && ident_is(ps, "PRIVILEGES")) {
        consume(ps);
        show_privileges_sql(sql, sizeof(sql));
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
// fallito lasciava il tipo già cambiato). COMMENT, COLLATE / CHARACTER SET e AFTER x / FIRST come in MySQL (la colonna
// ridefinita: COMMENT tolto se manca, senza COLLATE la colonna torna alla collation della tabella); gli altri attributi
// sono accettati
static void parse_modify_attrs(ParserState* ps, ASTNode* n) {
    n->alter_table.modify_full = true;
    while (ps->result->success && peek(ps).type != TOK_COMMA && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
        if (ident_is(ps, "COMMENT") && next_is(ps, 1, TOK_STRING)) {
            consume(ps);
            copy_text(ps, n->alter_table.alter_def.comment, sizeof(n->alter_table.alter_def.comment), consume(ps).text);
            continue;
        }
        if (peek(ps).type == TOK_AFTER) {
            consume(ps);
            Token ac = consume(ps);
            if (ac.type != TOK_IDENTIFIER || !ac.text) { parse_fail(ps, "Expected a column name after AFTER", ac); return; }
            copy_text(ps, n->alter_table.add_after, sizeof(n->alter_table.add_after), ac.text);
            continue;
        }
        if (ident_is(ps, "FIRST")) { consume(ps); n->alter_table.add_first = true; continue; }
        if (ident_is(ps, "AUTO_INCREMENT")) { consume(ps); n->alter_table.alter_def.auto_increment = true; continue; }
        if (ident_is(ps, "COLLATE") || ident_is(ps, "CHARSET") || ident_is(ps, "CHARACTER")) {
            parse_col_collation(ps, &n->alter_table.alter_def.flags);
            continue;
        }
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
// opzioni di tabella in ALTER TABLE (dump di phpMyAdmin: MODIFY ... AUTO_INCREMENT, AUTO_INCREMENT=4): COMMENT,
// AUTO_INCREMENT, [DEFAULT] CHARSET / COLLATE e CONVERT TO CHARACTER SET x [COLLATE y] si applicano (P3.13: prima la
// collation restava quella di CREATE TABLE); ENGINE, ROW_FORMAT, ALGORITHM, LOCK, ... sono accettate senza effetto
static bool parse_alter_table_option(ParserState* ps, ASTNode* n) {
    static const char* const OPTS[] = { "ENGINE", "AUTO_INCREMENT", "COMMENT", "ROW_FORMAT", "CHARSET", "CHARACTER", "COLLATE",
                                        "KEY_BLOCK_SIZE", "STATS_PERSISTENT", "STATS_AUTO_RECALC", "STATS_SAMPLE_PAGES", "PACK_KEYS",
                                        "CHECKSUM", "MAX_ROWS", "MIN_ROWS", "AVG_ROW_LENGTH", "DELAY_KEY_WRITE", "ALGORITHM", "LOCK",
                                        "INSERT_METHOD", "COMPRESSION", "ENCRYPTION", "TABLESPACE" };
    int save = ps->pos;
    bool deflt = ident_is(ps, "DEFAULT");
    if (deflt) consume(ps);
    if (ident_is(ps, "CONVERT") && !deflt) {                     // CONVERT TO CHARACTER SET x [COLLATE y]
        consume(ps);
        if (peek(ps).type == TOK_TO || ident_is(ps, "TO")) consume(ps);
        char cs[40] = "", co[40] = "";
        while (peek(ps).type != TOK_COMMA && peek(ps).type != TOK_SEMICOLON && peek(ps).type != TOK_EOF) {
            bool coll = ident_is(ps, "COLLATE");
            bool chs = ident_is(ps, "CHARSET") || ident_is(ps, "CHARACTER");
            bool chr = ident_is(ps, "CHARACTER");
            consume(ps);
            if (!coll && !chs) continue;
            if (chr && (ident_is(ps, "SET") || peek(ps).type == TOK_SET)) consume(ps);
            match(ps, TOK_EQ);
            Token v = consume(ps);
            if ((v.type != TOK_IDENTIFIER && v.type != TOK_STRING) || !v.text) { parse_fail(ps, "Expected a character set or collation name", v); return true; }
            if (coll) copy_text(ps, co, sizeof(co), v.text);
            else copy_text(ps, cs, sizeof(cs), v.text);
        }
        if (co[0]) sv_strlcpy(n->alter_table.opt_collation, sizeof(n->alter_table.opt_collation), co);
        else charset_default_collation(cs, n->alter_table.opt_collation, sizeof(n->alter_table.opt_collation));
        n->alter_table.opt_convert = true;
        n->alter_table.table_opts = true;
        if (!n->alter_table.opt_has_comment && n->alter_table.opt_auto_inc == 0) n->alter_table.opt_auto_inc = -1;
        return true;
    }
    int k = -1;
    for (size_t i = 0; i < sizeof(OPTS) / sizeof(OPTS[0]); i++) if (ident_is(ps, OPTS[i])) k = (int)i;
    if (k < 0 || (deflt && k != 4 && k != 5 && k != 6)) { ps->pos = save; return false; }
    Token o = consume(ps);
    if (!strcasecmp(o.text, "CHARACTER")) { if (ident_is(ps, "SET") || peek(ps).type == TOK_SET) consume(ps); else { ps->pos = save; return false; } }
    match(ps, TOK_EQ);
    Token v = consume(ps);
    if (v.type == TOK_EOF || v.type == TOK_SEMICOLON || v.type == TOK_COMMA) { parse_fail(ps, "Expected a value for the table option", v); return true; }
    n->alter_table.table_opts = true;
    if (!n->alter_table.opt_has_comment && n->alter_table.opt_auto_inc == 0) n->alter_table.opt_auto_inc = -1;
    if (!strcasecmp(o.text, "COMMENT")) {
        if (v.type != TOK_STRING) { parse_fail(ps, "Expected a quoted comment", v); return true; }
        copy_text(ps, n->alter_table.opt_comment, sizeof(n->alter_table.opt_comment), v.text);
        n->alter_table.opt_has_comment = true;
    } else if (!strcasecmp(o.text, "AUTO_INCREMENT")) {
        if (v.type != TOK_INTEGER || !v.text) { parse_fail(ps, "Expected a number after AUTO_INCREMENT =", v); return true; }
        n->alter_table.opt_auto_inc = atoll(v.text);
    } else if (k == 6 && v.text) {                                // COLLATE y: prevale su CHARSET x
        copy_text(ps, n->alter_table.opt_collation, sizeof(n->alter_table.opt_collation), v.text);
        for (char* q = n->alter_table.opt_collation; *q; q++) *q = (char)tolower((unsigned char)*q);
    } else if ((k == 4 || k == 5) && v.text) {                    // CHARSET x: la sua collation predefinita
        char co[40];
        charset_default_collation(v.text, co, sizeof(co));
        size_t cl = strcspn(co, "_"), ol = strcspn(n->alter_table.opt_collation, "_");
        // (COLLATE già dato dello stesso set resta: ALTER TABLE t CHARSET utf8mb4 COLLATE utf8mb4_bin, anche invertiti)
        if (!n->alter_table.opt_collation[0] || cl != ol || strncasecmp(co, n->alter_table.opt_collation, cl))
            sv_strlcpy(n->alter_table.opt_collation, sizeof(n->alter_table.opt_collation), co);
    }
    return true;
}

void parse_alter_op(ParserState* ps, ASTNode* n) {
            if (parse_alter_table_option(ps, n)) {        // ENGINE=InnoDB ROW_FORMAT=DYNAMIC ...: più opzioni senza virgola
                while (ps->result->success && parse_alter_table_option(ps, n)) ;
                return;
            }
            // ALTER {INDEX | KEY} nome {VISIBLE | INVISIBLE}
            if (peek(ps).type == TOK_ALTER && (next_is(ps, 1, TOK_INDEX) || next_is(ps, 1, TOK_KEY))) {
                consume(ps);
                consume(ps);
                Token in = consume(ps);
                if (in.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the index name", in); return; }
                if (!ident_is(ps, "VISIBLE") && !ident_is(ps, "INVISIBLE")) { parse_fail(ps, "Expected VISIBLE or INVISIBLE", peek(ps)); return; }
                n->alter_table.index_vis = ident_is(ps, "INVISIBLE") ? 2 : 1;
                consume(ps);
                copy_text(ps, n->alter_table.index_from, sizeof(n->alter_table.index_from), in.text);
                return;
            }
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
            } else if (ps->tokens->tokens[ps->pos - 1].type == TOK_RENAME && (peek(ps).type == TOK_INDEX || peek(ps).type == TOK_KEY)) {
                consume(ps);                                                   // RENAME {INDEX | KEY} a TO b
                Token a = consume(ps);
                if (a.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the index name", a); return; }
                if (!expect(ps, TOK_TO)) return;
                Token b = consume(ps);
                if (b.type != TOK_IDENTIFIER) { parse_fail(ps, "Expected the new index name after TO", b); return; }
                copy_text(ps, n->alter_table.index_from, sizeof(n->alter_table.index_from), a.text);
                copy_text(ps, n->alter_table.index_to, sizeof(n->alter_table.index_to), b.text);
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
                    uint8_t kind = ident_is(ps, "FULLTEXT") ? 1 : ident_is(ps, "SPATIAL") ? 2 : 0;
                    if (ident_is(ps, "FULLTEXT") || ident_is(ps, "SPATIAL")) { consume(ps); if (peek(ps).type == TOK_INDEX || peek(ps).type == TOK_KEY) consume(ps); }
                    else consume(ps);
                    char iname[SV_MAX_NAME_LEN] = "";
                    if (peek(ps).type == TOK_IDENTIFIER) copy_text(ps, iname, sizeof(iname), consume(ps).text);
                    parse_index_opts(ps, NULL);                                    // USING BTREE prima delle colonne
                    char cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];
                    int ncols = parse_key_list(ps, cols, SV_MAX_KEY_COLS);        // tutte le colonne (prima solo la prima)
                    if (!ps->result->success) return;
                    ASTNode* ix = sv_calloc(1, sizeof(ASTNode));
                    if (!ix) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    ix->type = NODE_CREATE_INDEX;
                    n->chain = ix;                                                 // liberato con n anche se le opzioni falliscono
                    n->alter_table.noop = true;
                    parse_index_opts(ps, &ix->create_index.invisible);
                    if (!iname[0] && cols[0][0] == FUNC_KEY_MARK)          // shortcut: un secondo indice funzionale senza nome dà "already exists" (MySQL usa _2)
                        sv_strlcpy(iname, sizeof(iname), "functional_index");
                    else if (!iname[0]) snprintf(iname, sizeof(iname), "%.24s_%.24s_index", n->alter_table.table_name, cols[0]);
                    sv_strlcpy(ix->create_index.index_name, sizeof(ix->create_index.index_name), iname);
                    sv_strlcpy(ix->create_index.table_name, sizeof(ix->create_index.table_name), n->alter_table.table_name);
                    sv_strlcpy(ix->create_index.col_name, sizeof(ix->create_index.col_name), cols[0]);
                    ix->create_index.cols = sv_calloc((size_t)ncols, sizeof(*ix->create_index.cols));
                    if (!ix->create_index.cols) { parse_fail(ps, "Out of memory", peek(ps)); return; }
                    for (int k = 0; k < ncols; k++) sv_strlcpy(ix->create_index.cols[k], sizeof(ix->create_index.cols[k]), cols[k]);
                    ix->create_index.ncols = ncols;
                    ix->create_index.fulltext = kind;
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
                    // AFTER colonna | FIRST di MySQL: la posizione della colonna nuova (CR-B10; prima andava in fondo)
                    if (match(ps, TOK_AFTER)) {
                        Token ac = consume(ps);
                        if (ac.type != TOK_IDENTIFIER || !ac.text) { parse_fail(ps, "Expected a column name after AFTER", ac); return; }
                        copy_text(ps, n->alter_table.add_after, sizeof(n->alter_table.add_after), ac.text);
                    } else if (ident_is(ps, "FIRST")) { consume(ps); n->alter_table.add_first = true; }
                    return;
                }
                free(n->alter_table.add);
                ConstraintDef* c = n->alter_table.add = sv_calloc(1, sizeof(*c));
                if (!c) { parse_fail(ps, "Out of memory", peek(ps)); return; }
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


