/*
SCOPO: sintassi MySQL di compatibilità (P4.31) fuori dal flusso principale di parser.c: code di COMMIT/ROLLBACK,
       statement di manutenzione e diagnostica minori. Tipi e funzioni comuni in parser_int.h.
*/
#include "parser_int.h"

// COMMIT / ROLLBACK [WORK] [AND [NO] CHAIN] [[NO] RELEASE]
void ps_txend(ParserState* ps, ASTNode* n) {
    if (ident_is(ps, "WORK")) consume(ps);
    if (match(ps, TOK_AND)) {
        bool no = ident_is(ps, "NO");
        if (no) consume(ps);
        if (!ident_is(ps, "CHAIN")) { parse_fail(ps, "Expected CHAIN after AND", peek(ps)); return; }
        consume(ps);
        n->tx_chain = !no;
    }
    bool no = ident_is(ps, "NO") && peek2_ident(ps, "RELEASE");
    if (no) consume(ps);
    if (ident_is(ps, "RELEASE")) {
        if (!no) { parse_fail(ps, "COMMIT/ROLLBACK RELEASE (closing the connection) is not supported: close the client instead", peek(ps)); return; }
        consume(ps);
    }
}

// PURGE {BINARY|MASTER} LOGS {TO 'file' | BEFORE espr}, RESET MASTER. L'istante di BEFORE è un'espressione qualsiasi
// (NOW() - INTERVAL 7 DAY): si analizza come SELECT espr e l'esecuzione legge il valore
void ps_purge(ParserState* ps, ASTNode* n) {
    n->type = NODE_PURGE_LOGS;
    if (ident_is(ps, "RESET")) { consume(ps); consume(ps); n->purge.reset = true; return; }
    consume(ps);
    if (!word_is(ps, "BINARY") && !word_is(ps, "MASTER")) { parse_fail(ps, "Expected BINARY or MASTER after PURGE", peek(ps)); return; }
    consume(ps);
    if (!word_is(ps, "LOGS")) { parse_fail(ps, "Expected LOGS: PURGE BINARY LOGS TO 'file' | BEFORE time", peek(ps)); return; }
    consume(ps);
    if (match(ps, TOK_TO)) {
        Token f = consume(ps);
        if (f.type != TOK_STRING || !f.text[0]) { parse_fail(ps, "Expected the log file name as a string: PURGE BINARY LOGS TO 'binlog.000003'", f); return; }
        copy_text(ps, n->purge.to, sizeof(n->purge.to), f.text);
        return;
    }
    if (peek(ps).type != TOK_BEFORE) { parse_fail(ps, "Expected TO or BEFORE: PURGE BINARY LOGS TO 'file' | BEFORE time", peek(ps)); return; }
    ps->tokens->tokens[ps->pos].type = TOK_SELECT;
    n->purge.before = parse_query(ps);
}

// HANDLER, XA e TABLESAMPLE: rifiutati con un messaggio che nomina la funzione (accettarli in silenzio mentirebbe).
// XA vorrebbe uno stato "prepared" durevole nel WAL; HANDLER è un cursore di basso livello di InnoDB/MyISAM
bool ps_refused(ParserState* ps) {
    const char* msg = NULL;
    if (ident_is(ps, "HANDLER")) msg = "HANDLER is not supported: use SELECT ... ORDER BY ... LIMIT to read a table in steps";
    else if (ident_is(ps, "XA")) msg = "XA transactions are not supported: use START TRANSACTION / COMMIT";
    else if (word_is(ps, "TABLESAMPLE")) msg = "TABLESAMPLE is not supported: use ORDER BY RAND() LIMIT n or WHERE RAND() < fraction";
    if (msg) parse_fail(ps, msg, peek(ps));
    return msg != NULL;
}
