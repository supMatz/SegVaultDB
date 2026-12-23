#include "lexer.h"
#include "../table/binesc.h"
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include "sv_alloc.h"

typedef struct {
    const char* start;
    const char* pos;
    int line;
    int col;
    const char* base;       // inizio del testo (offset dei token)
    const char* tok;        // inizio del token in corso
    const char* bol;        // inizio della riga in corso (colonna dei token)
} Lexer;

// token in costruzione, con il testo in un buffer (diventa un Token con il testo nel pool)
typedef struct {
    TokenType type;
    char      text[512];
    int       line;
    int       col;
    const char* ext;      // testo fuori dal buffer (nel sorgente, o letterali con escape oltre 511 byte), o NULL
    size_t      ext_len;
} LexTok;

// letterale stringa più lungo accettato (un testo ne conserva al massimo SV_MAX_TEXT_BYTES: il limite
// della colonna lo controlla l'executor con un messaggio preciso)
#define LEX_MAX_STRING SV_MAX_TEXT_BYTES

// riempie t (senza azzerare tutto il buffer: un token è lungo pochi byte)
static void make_token_into(LexTok* t, Lexer* lx, TokenType type) {
    t->type = type; t->line = lx->line; t->col = lx->col;
    t->ext = NULL;
    int len = (int)(lx->pos - lx->start);
    if (len < 0 || len >= (int)sizeof(t->text)) len = 0;
    memcpy(t->text, lx->start, (size_t)len);
    t->text[len] = '\0';
}

// come make_token_into ma senza copia: il testo resta nel sorgente e add_token lo porta nel pool
static void make_token_ref(LexTok* t, Lexer* lx, TokenType type) {
    t->type = type; t->line = lx->line; t->col = lx->col;
    t->ext = lx->start;
    t->ext_len = (size_t)(lx->pos - lx->start);
    if (t->ext_len >= sizeof(t->text)) t->ext_len = 0;   // (stesso limite di make_token_into)
}

// durante la scansione text contiene l'offset nel pool (il pool può spostarsi): i puntatori
// vengono sistemati alla fine
static int add_token(TokenList* list, const LexTok* t, Lexer* lx) {
    if (list->count >= list->capacity) {
        int nc = list->capacity ? list->capacity * 2 : 256;
        Token* nt = sv_realloc(list->tokens, (size_t)nc * sizeof(Token));
        if (!nt) return 0;
        list->tokens = nt;
        list->capacity = nc;
    }
    const char* src = t->ext ? t->ext : t->text;
    size_t l = (t->ext ? t->ext_len : strlen(t->text)) + 1;
    if (list->plen + l > list->pcap) {
        size_t nc = list->pcap ? list->pcap * 2 : 4096;
        while (nc < list->plen + l) nc *= 2;
        char* np = sv_realloc(list->pool, nc);
        if (!np) return 0;
        list->pool = np;
        list->pcap = nc;
    }
    memcpy(list->pool + list->plen, src, l - 1);
    list->pool[list->plen + l - 1] = '\0';
    Token* d = &list->tokens[list->count++];
    d->type = t->type;
    d->line = t->line;
    d->col = t->col;
    d->off = (int)(lx->tok - lx->base);
    d->end = (int)(lx->pos - lx->base);
    if (d->end < d->off) d->end = d->off;
    lx->tok = lx->pos;                        // (un secondo token dallo stesso passo comincia qui)
    d->text = (const char*)(uintptr_t)list->plen;
    list->plen += l;
    return 1;
}

static void skip_whitespace(Lexer* lx) {
    while (*lx->pos) {
        if (*lx->pos == ' ' || *lx->pos == '\t') lx->pos++;
        else if (*lx->pos == '\n') { lx->pos++; lx->line++; lx->bol = lx->pos; }
        else if (*lx->pos == '\r') { lx->pos++; }
        else break;
    }
}

// parole chiave del lexer (riservate: un nome con quel testo va tra backtick)
static const struct { const char* kw; TokenType type; } kws[] = {
        {"SELECT",TOK_SELECT},{"FROM",TOK_FROM},{"WHERE",TOK_WHERE},
        {"INSERT",TOK_INSERT},{"INTO",TOK_INTO},{"VALUES",TOK_VALUES},
        {"UPDATE",TOK_UPDATE},{"SET",TOK_SET},{"DELETE",TOK_DELETE},
        {"CREATE",TOK_CREATE},{"TABLE",TOK_TABLE},{"DATABASE",TOK_DATABASE},
        {"DROP",TOK_DROP},{"ALTER",TOK_ALTER},{"INDEX",TOK_INDEX},
        {"VIEW",TOK_VIEW},{"AND",TOK_AND},{"OR",TOK_OR},{"NOT",TOK_NOT},
        {"IN",TOK_IN},{"IS",TOK_IS},{"NULL",TOK_NULL},{"LIKE",TOK_LIKE},
        {"ORDER",TOK_ORDER},{"BY",TOK_BY},{"ASC",TOK_ASC},{"DESC",TOK_DESC},
        {"LIMIT",TOK_LIMIT},{"JOIN",TOK_JOIN},{"LEFT",TOK_LEFT},
        {"RIGHT",TOK_RIGHT},{"ON",TOK_ON},{"AS",TOK_AS},
        {"DISTINCT",TOK_DISTINCT},{"GROUP",TOK_GROUP},{"HAVING",TOK_HAVING},
        {"BEGIN",TOK_BEGIN},{"COMMIT",TOK_COMMIT},{"ROLLBACK",TOK_ROLLBACK},
        {"TRANSACTION",TOK_TRANSACTION},{"USE",TOK_USE},{"SHOW",TOK_SHOW},
        {"DESCRIBE",TOK_DESCRIBE},{"EXPLAIN",TOK_EXPLAIN},
        {"TRUNCATE",TOK_TRUNCATE},{"UNION",TOK_UNION},{"ALL",TOK_ALL},
        {"EXISTS",TOK_EXISTS},{"BETWEEN",TOK_BETWEEN},{"KEY",TOK_KEY},
        {"SAVEPOINT",TOK_SAVEPOINT},{"TO",TOK_TO},{"TRIGGER",TOK_TRIGGER},
        {"BEFORE",TOK_BEFORE},{"AFTER",TOK_AFTER},{"FOR",TOK_FOR},
        {"EACH",TOK_EACH},{"ROW",TOK_ROW},{"RENAME",TOK_RENAME},
        {"BOOLEAN",TOK_BOOLEAN},{"CASE",TOK_CASE},{"WHEN",TOK_WHEN},{"THEN",TOK_THEN},
        {"ELSE",TOK_ELSE},{"END",TOK_END},
};

// la parola chiave numero i (NULL oltre l'ultima): information_schema.KEYWORDS
const char* lexer_keyword_at(int i) { return i >= 0 && i < (int)(sizeof(kws) / sizeof(kws[0])) ? kws[i].kw : NULL; }

static TokenType keyword_or_id(const char* word, int len) {
    // tabella hash delle parole chiave (costruita al primo uso; il motore è usato sotto un mutex)
    enum { KW_SLOTS = 256 };
    static short slot[KW_SLOTS];
    static bool built = false;
    const int nkw = (int)(sizeof(kws) / sizeof(kws[0]));
    #define KW_HASH(h, s, l) do { h = 2166136261u; for (int q_ = 0; q_ < (l); q_++) { h ^= (unsigned)toupper((unsigned char)(s)[q_]); h *= 16777619u; } } while (0)
    if (!built) {
        for (int i = 0; i < KW_SLOTS; i++) slot[i] = -1;
        for (int i = 0; i < nkw; i++) {
            unsigned h;
            KW_HASH(h, kws[i].kw, (int)strlen(kws[i].kw));
            unsigned j = h & (KW_SLOTS - 1);
            while (slot[j] >= 0) j = (j + 1) & (KW_SLOTS - 1);
            slot[j] = (short)i;
        }
        built = true;
    }
    if (len > 16) return TOK_IDENTIFIER;               // nessuna parola chiave è così lunga
    unsigned h;
    KW_HASH(h, word, len);
    #undef KW_HASH
    for (unsigned j = h & (KW_SLOTS - 1); slot[j] >= 0; j = (j + 1) & (KW_SLOTS - 1)) {
        const char* k = kws[slot[j]].kw;
        if ((int)strlen(k) == len && strncasecmp(k, word, (size_t)len) == 0) return kws[slot[j]].type;
    }
    return TOK_IDENTIFIER;
}

TokenList* lexer_tokenize(const char* sql) {
    TokenList* list = sv_calloc(1, sizeof(TokenList));
    if (!list) return NULL;
    {   // spazio per i token e i loro testi in base alla lunghezza: un INSERT da 500 righe (3 500 token) faceva crescere
        // i due array a raddoppi, 6 % del caricamento in realloc. Al massimo un token ogni 2 byte, testi entro la lunghezza
        size_t len = strlen(sql);
        size_t nt = len / 3 + 16;
        if (nt > (1u << 20)) nt = 1u << 20;
        list->tokens = sv_try_malloc(nt * sizeof(Token));
        if (list->tokens) list->capacity = (int)nt;
        size_t pc = len + nt + 64;
        if (pc > (64u << 20)) pc = 64u << 20;
        list->pool = sv_try_malloc(pc);
        if (list->pool) list->pcap = pc;
    }

    Lexer lx;
    LexTok tok;                       // token in costruzione (riusato)
    tok.ext = NULL;
    char*  sbuf = NULL;               // testo dei letterali stringa (cresce a richiesta)
    size_t scap = 0;
    lx.start = lx.pos = lx.base = lx.tok = sql;
    lx.line = 1; lx.col = 1; lx.bol = sql;
    list->src = sql;
    bool in_exec = false;             // dentro un commento eseguibile di MySQL /*!40014 ... */

    while (*lx.pos) {
        skip_whitespace(&lx);

        if (!*lx.pos) break;

        lx.start = lx.tok = lx.pos;
        lx.col = (int)(lx.pos - lx.bol) + 1;   // in byte, dall'inizio della riga

        // fine del commento eseguibile: il contenuto era SQL normale
        if (in_exec && *lx.pos == '*' && *(lx.pos+1) == '/') { lx.pos += 2; in_exec = false; continue; }
        // /*!NNNNN ... */: MySQL lo esegue (mysqldump ci mette SET FOREIGN_KEY_CHECKS = 0, ...)
        if (!in_exec && *lx.pos == '/' && *(lx.pos+1) == '*' && *(lx.pos+2) == '!') {
            lx.pos += 3;
            while (isdigit((unsigned char)*lx.pos)) lx.pos++;
            in_exec = true;
            continue;
        }

        // Single-line comments ("--" e "#" di MySQL)
        if ((*lx.pos == '-' && *(lx.pos+1) == '-') || *lx.pos == '#') {
            while (*lx.pos && *lx.pos != '\n') lx.pos++;
            continue;
        }

        // Block comments
        if (*lx.pos == '/' && *(lx.pos+1) == '*') {
            lx.pos += 2;
            while (*lx.pos && !(*lx.pos == '*' && *(lx.pos+1) == '/')) {
                if (*lx.pos == '\n') { lx.line++; lx.bol = lx.pos + 1; }
                lx.pos++;
            }
            if (*lx.pos) lx.pos += 2;
            continue;
        }

        // Backtick-quoted identifiers (e.g. `table_name`)
        if (*lx.pos == '`') {
            lx.pos++;
            // `` dentro il nome vale un backtick, come in MySQL
            while (*lx.pos && !(*lx.pos == '`' && lx.pos[1] != '`')) { if (*lx.pos == '`') lx.pos++; lx.pos++; }
            make_token_into(&tok, &lx, TOK_IDENTIFIER);
            int blen = strlen(tok.text);
            if (blen > 0 && tok.text[0] == '`') memmove(tok.text, tok.text + 1, blen);
            for (char *r = tok.text, *w = tok.text; ; r++) {
                if (*r == '`' && r[1] == '`') r++;
                if (!(*w++ = *r)) break;
            }
            if (*lx.pos) lx.pos++;
            lx.start = lx.pos;
            add_token(list, &tok, &lx);
            continue;
        }

        // String literals: '' (o "") dentro la stringa vale un apice; \\ \' \" \n \t \r sono escape.
        // Il testo va in sbuf (nessun limite fisso, fino a LEX_MAX_STRING byte)
        if (*lx.pos == '\'' || *lx.pos == '"') {
            char quote = *lx.pos;
            tok.type = TOK_STRING; tok.line = lx.line; tok.col = lx.col; tok.text[0] = '\0'; tok.ext = NULL;
            size_t n = 0;
            bool overflow = false, oom = false;
            lx.pos++;
            // caso comune, niente da tradurre: una copia sola, dal sorgente al pool
            const char* sp = lx.pos;
            while (*sp && *sp != quote && *sp != '\\' && *sp != '\n') sp++;
            if (*sp == quote && sp[1] != quote && sp - lx.pos < LEX_MAX_STRING) {
                tok.ext = lx.pos; tok.ext_len = (size_t)(sp - lx.pos);
                lx.pos = lx.start = sp + 1;
                add_token(list, &tok, &lx);
                tok.ext = NULL;
                continue;
            }
            #define SPUT(chr) do { \
                if (n + 2 > scap) { \
                    if (n + 2 > LEX_MAX_STRING) { overflow = true; break; } \
                    size_t nc = scap ? scap * 2 : 1024; \
                    char* nb = sv_realloc(sbuf, nc); \
                    if (!nb) { oom = true; break; } \
                    sbuf = nb; scap = nc; \
                } \
                sbuf[n++] = (chr); \
            } while (0)
            while (*lx.pos) {
                char ch = *lx.pos;
                if (ch == quote) {
                    if (lx.pos[1] != quote) break;            // fine stringa
                    lx.pos += 2;                              // apice raddoppiato
                } else if (ch == '\\' && lx.pos[1]) {
                    char e = lx.pos[1];
                    lx.pos += 2;
                    switch (e) {
                        case 'n': ch = '\n'; break;
                        case 't': ch = '\t'; break;
                        case 'r': ch = '\r'; break;
                        case 'Z': ch = 0x1A; break;                // Ctrl-Z (mysqldump)
                        case '0':                                 // byte 0: forma interna C0 80 (binesc.h)
                            if (!overflow && !oom) SPUT((char)SV_BIN_ESC);
                            ch = (char)0x80;
                            break;
                        case '\\': case '\'': case '"': ch = e; break;
                        default:                              // escape sconosciuto: resta com'è
                            if (!overflow && !oom) SPUT('\\');
                            ch = e;
                            break;
                    }
                } else {
                    if (ch == '\n') { lx.line++; lx.bol = lx.pos + 1; }
                    lx.pos++;
                }
                // (un byte C0 grezzo resta com'è: i valori in forma interna rimessi in un testo SQL dai
                // percorsi interni, come UPDATE con JOIN o MERGE, tornano identici)
                if (!overflow && !oom) SPUT(ch);
            }
            #undef SPUT
            bool closed = *lx.pos != '\0';
            if (closed) lx.pos++;                             // apice di chiusura
            if (!closed) {
                snprintf(tok.text, sizeof(tok.text), "Unterminated string literal");
                tok.type = TOK_ERROR;
            } else if (overflow || oom) {
                snprintf(tok.text, sizeof(tok.text), oom ? "Out of memory reading a string literal"
                                                         : "String literal is longer than %u bytes", LEX_MAX_STRING);
                tok.type = TOK_ERROR;
            } else if (n < sizeof(tok.text)) {
                if (n) memcpy(tok.text, sbuf, n);
                tok.text[n] = '\0';
            } else {
                sbuf[n] = '\0';
                tok.ext = sbuf;
                tok.ext_len = n;
            }
            lx.start = lx.pos;
            add_token(list, &tok, &lx);
            tok.ext = NULL;
            continue;
        }

        // 0x4142 / X'4142' di MySQL (dump: immagini, campi binari): i byte diventano testo; se non sono
        // testo leggibile (zeri, byte di controllo) resta la forma 0x... (come la mostra phpMyAdmin)
        {
            bool hx0 = *lx.pos == '0' && (lx.pos[1] == 'x' || lx.pos[1] == 'X') && isxdigit((unsigned char)lx.pos[2]);
            bool hxq = (*lx.pos == 'x' || *lx.pos == 'X') && lx.pos[1] == '\'';
            const char* h = (hx0 || hxq) ? lx.pos + 2 : lx.pos;   // solo se i due caratteri ci sono
            const char* e = h;
            while ((hx0 || hxq) && isxdigit((unsigned char)*e)) e++;
            if (hxq && *e != '\'') hxq = false;
            if ((hx0 && !isalnum((unsigned char)*e) && *e != '_') || hxq) {
                size_t nd = (size_t)(e - h);
                size_t need = nd + 4;                    // (i byte codificati occupano al più 2 per 2 cifre)
                if (need > LEX_MAX_STRING) need = LEX_MAX_STRING;
                if (need > scap) { char* nb = sv_realloc(sbuf, need); if (nb) { sbuf = nb; scap = need; } }
                tok.type = TOK_STRING; tok.line = lx.line; tok.col = lx.col; tok.ext = NULL;
                size_t n = 0;
                bool text = sbuf && nd % 2 == 0;
                // i byte veri, anche 0x00 e di controllo (prima un valore binario restava il testo "0x...":
                // un BLOB di un dump --hex-blob diventava la sua scrittura esadecimale)
                for (size_t i = 0; text && i + 1 < nd && n + 2 < scap; i += 2) {
                    int hi = isdigit((unsigned char)h[i]) ? h[i] - '0' : (tolower((unsigned char)h[i]) - 'a' + 10);
                    int lo = isdigit((unsigned char)h[i + 1]) ? h[i + 1] - '0' : (tolower((unsigned char)h[i + 1]) - 'a' + 10);
                    n += sv_bin_put((uint8_t)(hi * 16 + lo), sbuf + n);
                }
                if (!text && sbuf) {                         // numero dispari di cifre: la forma esadecimale
                    n = 0;
                    if (n + 2 < scap) { sbuf[n++] = '0'; sbuf[n++] = 'x'; }
                    for (size_t i = 0; i < nd && n + 1 < scap; i++) sbuf[n++] = h[i];
                }
                if (!sbuf) n = 0;
                if (n < sizeof(tok.text)) { if (n) memcpy(tok.text, sbuf, n); tok.text[n] = '\0'; }
                else { sbuf[n] = '\0'; tok.ext = sbuf; tok.ext_len = n; }
                lx.pos = e + (hxq ? 1 : 0);
                lx.start = lx.pos;
                add_token(list, &tok, &lx);
                tok.ext = NULL;
                continue;
            }
        }

        // b'0101' / 0b0101 di MySQL (SHOW CREATE TABLE di MariaDB: BIT(4) DEFAULT b'101'): diventa l'intero
        // shortcut: sempre un intero (MySQL lo tratta da stringa binaria fuori dal contesto numerico), oltre 64 bit si tronca
        {
            bool bq = (*lx.pos == 'b' || *lx.pos == 'B') && lx.pos[1] == '\'';
            bool b0 = *lx.pos == '0' && lx.pos[1] == 'b' && (lx.pos[2] == '0' || lx.pos[2] == '1');
            const char* e = lx.pos + 2;
            unsigned long long v = 0;
            while ((bq || b0) && (*e == '0' || *e == '1')) v = (v << 1) | (unsigned long long)(*e++ - '0');
            if ((bq && *e == '\'') || (b0 && !isalnum((unsigned char)*e) && *e != '_')) {
                tok.type = TOK_INTEGER; tok.line = lx.line; tok.col = lx.col; tok.ext = NULL;
                snprintf(tok.text, sizeof(tok.text), "%llu", v);
                lx.pos = e + (bq ? 1 : 0);
                lx.start = lx.pos;
                add_token(list, &tok, &lx);
                continue;
            }
        }

        // Numbers: interi e decimali (un '-' iniziale fa parte del numero quando non può
        // essere una sottrazione, es. VALUES (1, -5) o WHERE x = -3)
        bool neg = false;
        if (*lx.pos == '-' && isdigit((unsigned char)lx.pos[1])) {
            TokenType pt = list->count > 0 ? list->tokens[list->count - 1].type : TOK_EOF;
            neg = !(pt == TOK_IDENTIFIER || pt == TOK_INTEGER || pt == TOK_FLOAT ||
                    pt == TOK_STRING || pt == TOK_RPAREN);
        }
        // ".5" (senza zero iniziale, come nei dump di Northwind): numero se non segue un nome (t.5 resta t . 5)
        bool lead_dot = false;
        if (*lx.pos == '.' && isdigit((unsigned char)lx.pos[1])) {
            TokenType pt = list->count > 0 ? list->tokens[list->count - 1].type : TOK_EOF;
            lead_dot = !(pt == TOK_IDENTIFIER || pt == TOK_RPAREN || pt == TOK_STRING);
        }
        if (isdigit((unsigned char)*lx.pos) || neg || lead_dot) {
            bool is_float = false;
            if (neg) lx.pos++;
            while (isdigit((unsigned char)*lx.pos) || (*lx.pos == '.' && !is_float)) {
                if (*lx.pos == '.') is_float = true;
                lx.pos++;
            }
            if ((*lx.pos == 'e' || *lx.pos == 'E') &&
                (isdigit((unsigned char)lx.pos[1]) ||
                 ((lx.pos[1] == '-' || lx.pos[1] == '+') && isdigit((unsigned char)lx.pos[2])))) {
                is_float = true;
                lx.pos += 2;
                while (isdigit((unsigned char)*lx.pos)) lx.pos++;
            }
            make_token_ref(&tok, &lx, is_float ? TOK_FLOAT : TOK_INTEGER);
            add_token(list, &tok, &lx);
            continue;
        }

        // @variabile, @`variabile`, @'variabile' (di sessione) e @@[session. | global.]variabile (di sistema)
        if (*lx.pos == '@') {
            bool sys = lx.pos[1] == '@';
            const char* p = lx.pos + (sys ? 2 : 1);
            char name[128];
            size_t nl = 0;
            if (!sys && (*p == '`' || *p == '\'' || *p == '"')) {
                char q = *p++;
                while (*p && *p != q && nl < sizeof(name) - 1) name[nl++] = *p++;
                if (*p == q) p++;
            } else {
                if (sys) {                         // global. resta nel nome: @@global.x è il valore globale (P1.19)
                    if (!strncasecmp(p, "session.", 8)) p += 8;
                    else if (!strncasecmp(p, "global.", 7)) { memcpy(name, "global.", 7); nl = 7; p += 7; }
                    else if (!strncasecmp(p, "local.", 6)) p += 6;
                }
                while ((isalnum((unsigned char)*p) || *p == '_' || *p == '$' || (!sys && *p == '.')) && nl < sizeof(name) - 1) name[nl++] = *p++;
            }
            name[nl] = '\0';
            if (nl && !(sys && nl == 7 && !strncasecmp(name, "global.", 7))) {
                lx.pos = p;
                tok.type = TOK_IDENTIFIER; tok.line = lx.line; tok.col = lx.col; tok.ext = NULL;
                snprintf(tok.text, sizeof(tok.text), "%s%s", sys ? "@@" : "@", name);
                add_token(list, &tok, &lx);
                lx.start = lx.pos;
                continue;
            }
        }

        // Identifiers and keywords
        if (isalpha((unsigned char)*lx.pos) || *lx.pos == '_') {
            while (isalnum((unsigned char)*lx.pos) || *lx.pos == '_') lx.pos++;
            TokenType tt = keyword_or_id(lx.start, (int)(lx.pos - lx.start));
            make_token_ref(&tok, &lx, tt);
            if (tt == TOK_IDENTIFIER && ((tok.ext_len == 4 && !strncasecmp(tok.ext, "TRUE", 4)) ||
                                         (tok.ext_len == 5 && !strncasecmp(tok.ext, "FALSE", 5)))) {
                bool on = tok.ext_len == 4;              // letterali booleani = 1 / 0
                tok.type = TOK_INTEGER; tok.ext = NULL;
                snprintf(tok.text, sizeof(tok.text), "%d", on ? 1 : 0);
            }
            add_token(list, &tok, &lx);
            continue;
        }

        // Single and double char operators
        TokenType tt = TOK_ERROR;
        int advance = 1;
        switch (*lx.pos) {
            case '*': tt = TOK_STAR; break;
            case ',': tt = TOK_COMMA; break;
            case ';': tt = TOK_SEMICOLON; break;
            case '.': tt = TOK_DOT; break;
            case '(': tt = TOK_LPAREN; break;
            case ')': tt = TOK_RPAREN; break;
            case '+': tt = TOK_PLUS; break;
            case '-': tt = TOK_MINUS; break;
            case '/': tt = TOK_SLASH; break;
            case '%': tt = TOK_PERCENT; break;
            case '=': tt = TOK_EQ; break;
            case '!': if (*(lx.pos+1) == '=') { tt = TOK_NEQ; advance = 2; } else tt = TOK_NOT; break;   // !x = NOT x
            case '<': tt = (lx.pos[1] == '=' && lx.pos[2] == '>') ? (advance=3,TOK_NSEQ)
                         : *(lx.pos+1) == '=' ? (advance=2,TOK_LE)
                         : *(lx.pos+1) == '>' ? (advance=2,TOK_NEQ)
                         : *(lx.pos+1) == '<' ? (advance=2,TOK_SHL) : TOK_LT; break;
            case '>': tt = *(lx.pos+1) == '=' ? (advance=2,TOK_GE)
                         : *(lx.pos+1) == '>' ? (advance=2,TOK_SHR) : TOK_GT; break;
            case ':': tt = *(lx.pos+1) == '=' ? (advance=2,TOK_ASSIGN) : TOK_COLON; break;
            case '|': tt = *(lx.pos+1) == '|' ? (advance=2,TOK_PIPES) : TOK_PIPE; break;
            case '&': tt = *(lx.pos+1) == '&' ? (advance=2,TOK_AMPAMP) : TOK_AMP; break;
            case '^': tt = TOK_CARET; break;
            case '~': tt = TOK_TILDE; break;
            case '?': tt = TOK_PARAM; break;
        }
        if (tt != TOK_ERROR) {
            lx.pos += advance;
            make_token_ref(&tok, &lx, tt);
            add_token(list, &tok, &lx);
            continue;
        }

        lx.pos++;
        make_token_ref(&tok, &lx, TOK_ERROR);
        add_token(list, &tok, &lx);
    }

    make_token_ref(&tok, &lx, TOK_EOF);
    add_token(list, &tok, &lx);
    for (int i = 0; i < list->count; i++)
        list->tokens[i].text = list->pool + (uintptr_t)list->tokens[i].text;
    free(sbuf);
    return list;
}

void lexer_free(TokenList* list) {
    if (!list) return;
    free(list->tokens);
    free(list->pool);
    free(list);
}
