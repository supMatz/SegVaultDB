// Stato e aiutanti comuni ai file del parser (parser.c, parse_*.c): privato di src/query. CR-M6: parser.c era di
// 6 000 righe. peek / consume / match sono static inline: chiamati per ogni token, anche negli import di massa.
#ifndef SV_PARSER_INT_H
#define SV_PARSER_INT_H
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
    char       qual_db[SV_MAX_NAME_LEN];    // database dei nomi db.tabella dello statement ("" = nessuno)
    bool       plain_table;    // lo statement usa anche tabelle senza database
    int        gs_nested;      // rilettura di una SELECT con ROLLUP / CUBE / GROUPING SETS (un ramo)
    char       tok_db[SV_MAX_NAME_LEN];     // database dell'ultimo nome di tabella letto ("" = senza)
    int        ndbs;
    int        ntables;        // nomi di tabella letti nello statement (il primo è la destinazione di INSERT / UPDATE / DELETE)
    bool       first_qualified;
    // in fondo e fuori dall'azzeramento di parser_parse (12 KB): si leggono solo le prime ndbs
    char       dbs[SV_MAX_STMT_DBS][SV_MAX_NAME_LEN];   // tutti i database nominati dallo statement
} ParserState;

#define MAX_EXPR_DEPTH 128     // parentesi, operatori e funzioni annidati

// l'ultimo token è sempre TOK_EOF: non si va mai oltre (prima consume() avanzava fuori
// dall'array e i messaggi d'errore leggevano memoria non inizializzata)
static inline Token peek(ParserState* ps) {
    int last = ps->tokens->count - 1;
    return ps->tokens->tokens[ps->pos < last ? ps->pos : last];
}
static inline Token consume(ParserState* ps) {
    Token t = peek(ps);
    if (ps->pos < ps->tokens->count - 1) ps->pos++;
    return t;
}
static inline bool match(ParserState* ps, TokenType tt) {
    if (peek(ps).type == tt) { consume(ps); return true; }
    return false;
}

// nomi qualificati dello statement salvati e ripresi (subquery, corpi delle routine)
typedef struct { char qual_db[SV_MAX_NAME_LEN]; bool plain, first; int ndbs, ntables; } QualSave;
#define SV_MAX_ROUTINE_PARAMS 1024        // parametri di una routine / argomenti di CALL (P3.12: erano 32)

#define MAX_FUNC_ARGS 32                 // posti iniziali di una lista di argomenti (cresce: args_room)
// segnaposto ? del prepared statement in analisi (P2.2): attivo solo dentro parser_params_begin / _end
typedef struct { bool on; ASTExpr** v; int n, cap; } PlaceholderReg;

// ── funzioni condivise fra i file del parser ──
bool word_is(ParserState* ps, const char* word);
bool win_add(WindowSpec* w, bool is_ord, ASTExpr* x, bool desc);
bool view_option(Token t);
bool tokens_text(ParserState* ps, int from, int to, char* out, size_t cap);
char* text_dup(ParserState* ps, int from, int to);
Token table_tok(ParserState* ps);
bool stmt_take_quals(ParserState* ps, ASTNode* stmt);
bool query_starts(ParserState* ps, int ahead);
bool query_starts_p(ParserState* ps, int ahead);
void qual_save(const ParserState* ps, QualSave* q);
void qual_restore(ParserState* ps, const QualSave* q);
void preg_add(ASTExpr* e);
bool peek2_ident(ParserState* ps, const char* w);
void parse_window_spec(ParserState* ps, WindowSpec* w);
void parse_view_def(ParserState* ps, ASTNode* n);
bool parse_type_spec(ParserState* ps, ColumnDef* cd);
void parse_trigger_rest(ParserState* ps, TrigProgram* p);
bool parse_target(ParserState* ps, char* out, size_t n);
ASTNode* parse_statement(ParserState* ps);
ASTNode* ps_load_data(ParserState* ps, ASTNode* n);     // parse_load.c
void parse_merge(ParserState* ps, ASTNode* n);          // parse_load.c
bool tf_here(ParserState* ps);                          // parse_tablefunc.c
void ps_purge(ParserState* ps, ASTNode* n);
void ps_txend(ParserState* ps, ASTNode* n);               // parse_compat.c
bool ps_refused(ParserState* ps);                         // HANDLER, XA, TABLESAMPLE: errore con il nome
TableFunc* parse_table_func(ParserState* ps, char* alias, size_t acap);
void tf_free(TableFunc* t);
void parse_table_alias(ParserState* ps, char* alias, size_t cap);
char* expr_text(ParserState* ps);                       // testo di un'espressione
ASTNode* parse_show_mysql(ParserState* ps);
ASTNode* parse_select(ParserState* ps);
ASTNode* parse_query(ParserState* ps);
ASTExpr* parse_primary(ParserState* ps);
void parse_fail(ParserState* ps, const char* msg, Token at);
ASTExpr* parse_expr(ParserState* ps);
void parse_event(ParserState* ps, ASTNode* n, int op);
void parse_create_table(ParserState* ps, ASTNode* n);
ASTNode* parse_create_procedure(ParserState* ps, ASTNode* n, bool is_function);
void parse_alter_op(ParserState* ps, ASTNode* n);
int  parse_key_list(ParserState* ps, char names[][SV_MAX_NAME_LEN], int max);   // parse_ddl.c: colonne o (espressioni)
void parse_index_opts(ParserState* ps, bool* invisible);       // parse_ddl.c: USING, COMMENT, [IN]VISIBLE
bool next_is(ParserState* ps, int ahead, TokenType tt);
ASTExpr* new_expr(ExprType type);
extern _Thread_local ExprSlab** g_expr_slab;   // non NULL: new_expr prende i nodi da questi blocchi
ASTExpr* new_binary(OpType op, ASTExpr* l, ASTExpr* r);
bool names_push(ParserState* ps, char (**arr)[SV_MAX_NAME_LEN], int* n, int* cap, const char* text);
bool ident_is(ParserState* ps, const char* word);
extern _Thread_local PlaceholderReg g_preg;
void free_node(ASTNode* n);
bool expect(ParserState* ps, TokenType tt);
bool del_target_push(ParserState* ps, ASTNode* n, Token t);
void copy_text(ParserState* ps, char* dst, size_t cap, const char* src);
bool args_room(ASTExpr*** args, int n, int* cap);

#endif
