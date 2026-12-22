// Indici funzionali (MySQL 8, P4.26): KEY k ((a + 1)) diventa una colonna calcolata nascosta "!hidden!k!n" con
// quell'espressione, e l'indice usa la colonna. Il planner riconosce l'espressione nella WHERE (select_plan.c).
#include "common.h"
#include "sv_alloc.h"
#include "executor.h"
#include "exec_int.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

enum { K_INT, K_DBL, K_TEXT, K_DATE, K_DATETIME };

static int col_kind(const Column* c) {
    switch (c->type) {
        case SV_TYPE_INT: case SV_TYPE_BIGINT: case SV_TYPE_BOOL: return K_INT;
        case SV_TYPE_FLOAT: case SV_TYPE_DECIMAL:                 return K_DBL;
        case SV_TYPE_DATE:                                        return K_DATE;
        case SV_TYPE_DATETIME:                                    return K_DATETIME;
        default:                                                  return K_TEXT;
    }
}

// shortcut: tipo dedotto da poche regole statiche (aritmetica, colonne, una manciata di funzioni; il resto TEXT),
// passare al tipo di risultato dell'executor se un indice funzionale reale ne ha bisogno
static int expr_kind(const ASTExpr* e, TableSchema* ts) {
    if (!e) return K_TEXT;
    switch (e->type) {
        case EXPR_INT:   return K_INT;
        case EXPR_FLOAT: return K_DBL;
        case EXPR_COLUMN: { int i = catalog_get_col_index(ts, e->col_name); return i < 0 ? K_TEXT : col_kind(&ts->columns[i]); }
        case EXPR_UNARY: return e->op == OP_NEG ? expr_kind(e->left, ts) : K_INT;
        case EXPR_BINARY:
            if (e->op == OP_DIV) return K_DBL;
            if (e->op == OP_PLUS || e->op == OP_MINUS || e->op == OP_MUL || e->op == OP_MOD) {
                int l = expr_kind(e->left, ts), r = expr_kind(e->right, ts);
                return l == K_INT && r == K_INT ? K_INT : K_DBL;
            }
            return K_INT;                                           // confronti, AND/OR: 0 o 1
        case EXPR_FUNC: {
            static const char* ints[] = { "LENGTH", "CHAR_LENGTH", "OCTET_LENGTH", "YEAR", "MONTH", "DAY", "DAYOFMONTH",
                                          "HOUR", "MINUTE", "DAYOFWEEK", "DAYOFYEAR", "WEEK", "QUARTER", NULL };
            for (int i = 0; ints[i]; i++) if (!strcmp(e->func, ints[i])) return K_INT;
            if (!strcmp(e->func, "DATE")) return K_DATE;
            if (!strcmp(e->func, "ABS") && e->nargs == 1) return expr_kind(e->args[0], ts);
            return K_TEXT;
        }
        default: return K_TEXT;
    }
}

// tipo della colonna nascosta
static void infer_type(const ASTExpr* e, TableSchema* ts, ColumnDef* cd) {
    if (e && e->type == EXPR_COLUMN) {
        int i = catalog_get_col_index(ts, e->col_name);
        if (i >= 0) {
            const Column* c = &ts->columns[i];
            sv_strlcpy(cd->type, sizeof(cd->type), datatype_name(c->type));
            cd->size = c->size;
            if (c->type == SV_TYPE_DECIMAL && c->decimal_prec > 0) { cd->has_scale = true; cd->scale = c->decimal_prec - 1; }
            return;
        }
    }
    if (e && e->type == EXPR_FUNC && !strcmp(e->func, "CAST") && e->nargs == 2 && e->args[1]->type == EXPR_STRING) {
        const char* t = e->args[1]->str_val;
        int p = 0, s = 0;
        if (!strncmp(t, "UNSIGNED", 8) || !strncmp(t, "SIGNED", 6) || !strncmp(t, "INT", 3)) { strcpy(cd->type, "BIGINT"); return; }
        if (sscanf(t, "CHAR(%d)", &p) == 1 && p > 0) { strcpy(cd->type, "VARCHAR"); cd->size = p; return; }
        if (!strcmp(t, "DATE") || !strcmp(t, "DATETIME")) { sv_strlcpy(cd->type, sizeof(cd->type), t); return; }
        if (sscanf(t, "DECIMAL(%d,%d)", &p, &s) >= 1) { strcpy(cd->type, "DECIMAL"); cd->size = p; cd->scale = s; cd->has_scale = true; return; }
        if (!strcmp(t, "DOUBLE") || !strcmp(t, "FLOAT") || !strcmp(t, "REAL")) { strcpy(cd->type, "FLOAT"); return; }
    }
    static const char* names[] = { "BIGINT", "FLOAT", "TEXT", "DATE", "DATETIME" };
    strcpy(cd->type, names[expr_kind(e, ts)]);
}

static QueryResult* alter_hidden(ExecCtx* ctx, const char* table, ColumnDef* add_cd, const char* drop) {
    ASTNode add, alt;
    memset(&add, 0, sizeof(add));
    memset(&alt, 0, sizeof(alt));
    add.type = NODE_CREATE_TABLE;
    add.create_table.columns = add_cd;
    add.create_table.num_columns = add.create_table.cap_columns = add_cd ? 1 : 0;
    alt.type = NODE_ALTER_TABLE;
    sv_strlcpy(alt.alter_table.table_name, sizeof(alt.alter_table.table_name), table);
    if (add_cd) alt.alter_table.add_column = &add;
    else sv_strlcpy(alt.alter_table.drop_column, sizeof(alt.alter_table.drop_column), drop);
    return exec_alter_table(ctx, &alt);
}

static void drop_hidden(ExecCtx* ctx, const char* table, const char* col) {
    db_result_free(alter_hidden(ctx, table, NULL, col));
}

const char* func_index_columns(ExecCtx* ctx, const char* db, const char* table, const char* index, int fulltext,
                               char (*cols)[SV_MAX_NAME_LEN], int ncols, char* msg, size_t mn) {
    int made[SV_MAX_KEY_COLS], nmade = 0;
    for (int k = 0; k < ncols; k++) {
        if (cols[k][0] != FUNC_KEY_MARK) continue;
        const char* fail = NULL;
        if (fulltext) fail = "Functional key parts are not supported in FULLTEXT or SPATIAL indexes";
        TableSchema* ts = fail ? NULL : catalog_get_table(ctx->catalog, db, table);
        if (!fail && !ts) fail = "Table not found";
        ColumnDef cd;
        memset(&cd, 0, sizeof(cd));
        if (!fail) {
            char err[256] = "";
            TokenList* tk = lexer_tokenize(cols[k] + 1);
            ASTExpr* e = tk ? parser_parse_expr(tk, err, sizeof err) : NULL;
            if (!e) { snprintf(msg, mn, "Invalid functional key part: %.200s", err[0] ? err : "out of memory"); fail = msg; }
            else infer_type(e, ts, &cd);
            ast_expr_free(e);
            if (tk) lexer_free(tk);
        }
        if (!fail) {
            snprintf(cd.name, sizeof(cd.name), "!hidden!%.160s!%d", index, k);
            cd.nullable = true;
            cd.flags = COLF_GENERATED | COLF_HIDDEN;
            sv_strlcpy(cd.comment, sizeof(cd.comment), cols[k] + 1);
            QueryResult* r = alter_hidden(ctx, table, &cd, NULL);
            if (!r || !r->success) { sv_strlcpy(msg, mn, r ? r->error : "Out of memory"); fail = msg; }
            db_result_free(r);
        }
        if (fail) {                                                 // le colonne già aggiunte se ne vanno
            for (int i = 0; i < nmade; i++) drop_hidden(ctx, table, cols[made[i]]);
            return fail;
        }
        sv_strlcpy(cols[k], sizeof(cols[k]), cd.name);
        made[nmade++] = k;
    }
    return NULL;
}

void func_index_drop_hidden(ExecCtx* ctx, const char* db, const char* table, const Index* ix) {
    char names[SV_MAX_KEY_COLS + 1][SV_MAX_NAME_LEN];
    int n = 0;
    TableSchema* ts = catalog_get_table(ctx->catalog, db, table);
    if (!ts) return;
    for (int k = -1; k < ix->ncols; k++) {
        const char* c = k < 0 ? ix->col_name : ix->cols[k];
        int i = catalog_get_col_index(ts, c);
        if (i >= 0 && (ts->columns[i].flags & COLF_HIDDEN)) {
            bool dup = false;
            for (int j = 0; j < n; j++) dup |= !strcmp(names[j], c);
            if (!dup) sv_strlcpy(names[n++], sizeof(names[0]), c);
        }
    }
    for (int j = 0; j < n; j++) drop_hidden(ctx, table, names[j]);
}

// ── riscrittura nel planner ──

static void qualify(ASTExpr* e, const char* t) {
    if (!e) return;
    if (e->type == EXPR_COLUMN && !e->table_name[0]) sv_strlcpy(e->table_name, sizeof(e->table_name), t);
    qualify(e->left, t);
    qualify(e->right, t);
    for (int i = 0; i < e->nargs; i++) qualify(e->args[i], t);
}

typedef struct { ASTExpr* e; int s, c; } FiCand;

static void fi_walk(ASTExpr** slot, const FiCand* cand, int nc, BindCtx* b) {
    ASTExpr* e = *slot;
    if (!e || e->type == EXPR_SUBQUERY) return;                     // una subquery ha i suoi nomi
    for (int i = 0; i < nc; i++) {
        if (!expr_same(e, cand[i].e)) continue;
        ASTExpr* col = sv_calloc(1, sizeof(ASTExpr));
        if (!col) return;
        col->type = EXPR_COLUMN;
        col->depth = 1;
        sv_strlcpy(col->table_name, sizeof(col->table_name), b->src[cand[i].s].name);
        sv_strlcpy(col->col_name, sizeof(col->col_name), b->src[cand[i].s].ts->columns[cand[i].c].name);
        col->bound = BOUND_MAKE(cand[i].s, cand[i].c);
        src_need(&b->src[cand[i].s], cand[i].c);
        ast_expr_free(e);
        *slot = col;
        return;
    }
    fi_walk(&e->left, cand, nc, b);
    fi_walk(&e->right, cand, nc, b);
    for (int i = 0; i < e->nargs; i++) fi_walk(&e->args[i], cand, nc, b);
}

// colonna calcolata dell'utente (STORED o VIRTUAL) prima colonna di un indice: anche la sua espressione nella WHERE
// usa l'indice, come in MySQL (MO2). Solo se il valore tenuto è proprio quello dell'espressione: intero o testo con
// lo stesso tipo dedotto e senza COLLATE propria (un DECIMAL arrotonda, un INT da a / 2 tronca)
// shortcut: un VARCHAR troppo corto fuori da STRICT tronca il valore tenuto e la WHERE riscritta non trova più la riga;
// confrontare la lunghezza dichiarata se capita
static bool gen_indexed(TableSchema* ts, int c) {
    const Column* col = &ts->columns[c];
    int k = col_kind(col);
    if (!(col->flags & COLF_GENERATED) || (col->flags & (COLF_CI | COLF_BIN)) || (k != K_INT && k != K_TEXT)) return false;
    for (int i = 0; i < ts->num_indexes; i++)
        if (!ts->indexes[i].invisible && !ts->indexes[i].fulltext && !strcmp(ts->indexes[i].col_name, col->name)) return true;
    return false;
}

// le sottoespressioni della WHERE (già legata) uguali a quella di una colonna nascosta diventano quella colonna,
// così il planner trova l'indice. shortcut: l'AST è cambiato sul posto (negli statement preparati resta riscritto,
// ed è giusto finché l'indice esiste: dopo un DROP INDEX il nome nascosto non si risolve più), e le espressioni si
// riparsano a ogni SELECT sulle tabelle con indici funzionali; cache per tabella se diventa un costo
void func_index_rewrite(ASTExpr** where, BindCtx* b) {
    if (!where || !*where || b->err[0]) return;
    FiCand cand[16];
    int nc = 0;
    for (int s = 0; s < b->nsrc; s++) {
        TableSchema* ts = b->src[s].ts;
        for (int c = 0; ts && c < ts->num_columns && nc < 16; c++) {
            bool user = !(ts->columns[c].flags & COLF_HIDDEN);
            if (user && !gen_indexed(ts, c)) continue;
            char err[128];
            TokenList* tk = lexer_tokenize(ts->columns[c].comment);
            ASTExpr* e = tk ? parser_parse_expr(tk, err, sizeof err) : NULL;
            if (tk) lexer_free(tk);
            if (!e) continue;
            // AS (a): resta a, che può avere un indice suo (la chiave primaria)
            if (user && (e->type == EXPR_COLUMN || expr_kind(e, ts) != col_kind(&ts->columns[c]))) { ast_expr_free(e); continue; }
            qualify(e, b->src[s].name);
            bind_expr(e, b);
            if (b->err[0]) { b->err[0] = '\0'; ast_expr_free(e); continue; }
            cand[nc++] = (FiCand){ e, s, c };
        }
    }
    if (nc) fi_walk(where, cand, nc, b);
    for (int i = 0; i < nc; i++) ast_expr_free(cand[i].e);
}
