#include "mysql_import.h"
#include "../widgets/sql_text.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "../../include/sv_strbuf.h"

typedef SvStrBuf Buf;                                        // buffer comune (CR-B2)
#define put svsb_put
#define puts_ svsb_puts

bool mysql_looks_like_dump(const char* sql) {
    if (!sql) return false;
    return strstr(sql, "MySQL dump") || strstr(sql, "MariaDB dump") || strstr(sql, "phpMyAdmin SQL Dump") ||
           strstr(sql, "ENGINE=") || strstr(sql, "LOCK TABLES") || strstr(sql, "/*!40101") ||
           !strncasecmp(sql, "DELIMITER ", 10) || strstr(sql, "\nDELIMITER ") || strstr(sql, "\ndelimiter ");
}

// ── token di una definizione: parola, stringa, `nome`, (gruppo), simbolo ──
typedef enum { T_WORD, T_STR, T_BQ, T_PAREN, T_PUNCT } TType;
typedef struct { TType t; const char* s; int n; } Tk;

static int skip_quoted(const char* s, int i, int n, char q) {
    for (i++; i < n; i++) {
        if (s[i] == '\\' && q != '`') { i++; continue; }
        if (s[i] == q) { if (i + 1 < n && s[i + 1] == q) { i++; continue; } return i + 1; }
    }
    return n;
}

static int tokenize(const char* s, int n, Tk* out, int max) {
    int k = 0, i = 0;
    while (i < n && k < max) {
        char c = s[i];
        if (isspace((unsigned char)c)) { i++; continue; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {          // commento /* ... */ (anche /*! ... */)
            const char* e = strstr(s + i + 2, "*/");
            i = e && e - s < n ? (int)(e - s) + 2 : n;
            continue;
        }
        Tk t = { T_PUNCT, s + i, 1 };
        if (c == '\'' || c == '"') { int e = skip_quoted(s, i, n, c); t = (Tk){ T_STR, s + i, e - i }; }
        else if (c == '`') { int e = skip_quoted(s, i, n, '`'); t = (Tk){ T_BQ, s + i, e - i }; }
        else if (c == '(') {
            int d = 0, j = i;
            for (; j < n; j++) {
                if (s[j] == '\'' || s[j] == '"' || s[j] == '`') { j = skip_quoted(s, j, n, s[j]) - 1; continue; }
                if (s[j] == '(') d++;
                else if (s[j] == ')' && --d == 0) { j++; break; }
            }
            t = (Tk){ T_PAREN, s + i, j - i };
        } else if (isalnum((unsigned char)c) || c == '_' || c == '$' || c == '.' || c == '-' || c == '+') {
            int j = i;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_' || s[j] == '$' || s[j] == '.' || ((s[j] == '-' || s[j] == '+') && j == i))) j++;
            t = (Tk){ T_WORD, s + i, j - i };
        }
        out[k++] = t;
        i += t.n;
    }
    return k;
}

static bool is(const Tk* t, const char* w) { return t->t == T_WORD && (int)strlen(w) == t->n && !strncasecmp(t->s, w, (size_t)t->n); }

// Prima della divisione in istruzioni:
//  - DELIMITER ;; ... ;; (procedure e trigger dei dump): le righe DELIMITER spariscono e il
//    delimitatore scelto diventa ';' (dentro BEGIN ... END i ';' non separano comunque)
//  - i commenti versionati di viste, trigger e procedure (/*!50001 CREATE VIEW ... */,
//    /*!50003 TRIGGER ... */, /*!50013 DEFINER=... */, eventi: /*!50106 EVENT ... */, /*!50117 DEFINER=... */)
//    diventano testo normale: MySQL li esegue.
//    Gli altri (/*!40101 SET ... */, /*!80016 DEFAULT ENCRYPTION ... */) restano commenti.
static bool versioned_ok(const char* p) {
    static const char* const V[] = { "50001", "50003", "50013", "50017", "50020", "50106", "50117" };
    for (int i = 0; i < 7; i++) if (!strncmp(p, V[i], 5)) return true;
    return false;
}

// ── lettura in streaming (P4.6) ─────────────────────────────────
// Lo script arriva a pezzi (letture da 1 MB di un dump da GB): le righe complete passano per la preparazione
// (DELIMITER, commenti versionati), il testo preparato si divide con sql_split ogni volta che arriva un ';', e ogni
// statement completo esce subito (tradotto se è un dump). In memoria resta solo lo statement in corso. mysql_translate
// è lo stesso codice su tutto il testo in una volta: i due modi danno sempre gli stessi statement

struct SqlStream {
    bool   mysql;          // dump di MySQL: SET / LOCK saltati, START TRANSACTION -> BEGIN (altrimenti passano così)
    char   delim[16];
    size_t dl;
    char   qs;             // dentro una stringa / un nome con questo carattere (0 = no)
    bool   esc;            // carattere precedente '\' dentro una stringa
    bool   cm;             // dentro un commento /* ... */ (il testo in cbuf)
    Buf    cbuf;
    Buf    line;           // riga incompleta in attesa del '\n'
    Buf    text;           // testo preparato non ancora diviso in statement
    bool   semi;           // un ';' arrivato in text dall'ultima divisione
    long long consumed;    // byte di testo preparato già usciti (posizione degli statement, per gli errori)
    MyImportStats st;
    SqlStmtFn fn;
    void*  ud;
    bool   stop;           // fn ha chiesto di fermarsi
};

SqlStream* sqls_new(bool mysql_dump, SqlStmtFn fn, void* ud) {
    SqlStream* x = calloc(1, sizeof(*x));
    if (!x) return NULL;
    x->mysql = mysql_dump;
    x->delim[0] = ';';
    x->dl = 1;
    x->fn = fn;
    x->ud = ud;
    return x;
}

void sqls_free(SqlStream* x) {
    if (!x) return;
    free(x->cbuf.p); free(x->line.p); free(x->text.p);
    free(x);
}

const MyImportStats* sqls_stats(const SqlStream* x) { return &x->st; }
bool sqls_oom(const SqlStream* x) { return x->cbuf.oom || x->line.oom || x->text.oom; }

// uno statement completo (senza il ';'): filtro dei dump e consegna
static void emit(SqlStream* x, const char* s, int sn) {
    if (x->stop) return;
    if (!x->mysql) {
        x->st.statements++;
        if (!x->fn(x->ud, s, (size_t)sn)) x->stop = true;
        return;
    }
    Tk tk[6];
    int k = tokenize(s, sn, tk, 6);
    if (!k) { x->st.skipped++; return; }                            // solo /*! ... */
    // SET FOREIGN_KEY_CHECKS resta: con i controlli spenti i dati possono arrivare in qualunque ordine
    bool fkset = false;                     // SET ... FOREIGN_KEY_CHECKS = ... (anche dopo @OLD_... = @@...)
    for (int q = 0; is(&tk[0], "SET") && q + 18 <= sn; q++) if (!strncasecmp(s + q, "FOREIGN_KEY_CHECKS", 18)) { fkset = true; break; }
    if (!fkset && (is(&tk[0], "SET") || is(&tk[0], "LOCK") || is(&tk[0], "UNLOCK") ||
                   (is(&tk[0], "ALTER") && k >= 4 && is(&tk[1], "TABLE") && (is(&tk[3], "DISABLE") || is(&tk[3], "ENABLE"))))) { x->st.skipped++; return; }
    x->st.statements++;
    if (!fkset && is(&tk[0], "START") && k >= 2 && is(&tk[1], "TRANSACTION")) { if (!x->fn(x->ud, "BEGIN", 5)) x->stop = true; return; }
    // CREATE TABLE: il motore capisce il dialetto di MySQL (tipi, KEY, FULLTEXT, ENGINE=, ...): passa così com'è
    if (!x->fn(x->ud, s, (size_t)sn)) x->stop = true;
}

// statement completi del testo preparato (all: anche l'ultimo, senza ';' finale)
static void split_out(SqlStream* x, bool all) {
    x->semi = false;
    if (!x->text.n) return;
    int len = (int)x->text.n, cap = 64, n;
    SqlRange stackr[64];
    SqlRange* r = stackr;
    for (;;) {
        n = sql_split(x->text.p, len, r, cap);
        if (n < cap) break;
        if (r != stackr) free(r);
        cap *= 4;
        r = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!r) { x->text.oom = true; return; }
    }
    // l'ultimo intervallo può essere incompleto (manca ancora il suo ';'): resta, a meno che non sia la fine
    int keep = all ? n : n - 1;
    if (n > 0 && !all && r[n - 1].end_semi > r[n - 1].end && r[n - 1].end_semi == len) keep = n;   // finisce col ';'
    int cut = 0;
    for (int i = 0; i < keep && !x->stop; i++) {
        if (r[i].has_code) emit(x, x->text.p + r[i].code_start, r[i].end - r[i].code_start);
        cut = r[i].end_semi;
    }
    if (r != stackr) free(r);
    if (cut > 0) {
        memmove(x->text.p, x->text.p + cut, x->text.n - (size_t)cut);
        x->text.n -= (size_t)cut;
        x->text.p[x->text.n] = '\0';
        x->consumed += cut;
    }
}

// fine di un commento /* ... */ in cbuf: i versionati di viste / trigger / procedure / FOREIGN_KEY_CHECKS diventano testo
static void comment_done(SqlStream* x) {
    const char* c = x->cbuf.p;
    size_t n = x->cbuf.n;
    bool closed = n >= 4 && c[n - 2] == '*' && c[n - 1] == '/';
    bool fk = false;
    for (size_t q = 3; q + 18 <= (closed ? n - 2 : n); q++) if (!strncasecmp(c + q, "FOREIGN_KEY_CHECKS", 18)) { fk = true; break; }
    if (n >= 3 && c[2] == '!' && n >= 8 && (versioned_ok(c + 3) || fk)) {
        puts_(&x->text, " ");
        put(&x->text, c + 8, (closed ? n - 2 : n) - 8);
        puts_(&x->text, " ");
        x->semi = true;                                       // (il testo può contenere dei ';')
    } else put(&x->text, c, n);
    x->cbuf.n = 0;
    x->cm = false;
}

// una riga completa (con il suo '\n', se c'è)
static void prep_line(SqlStream* x, const char* in, size_t n) {
    size_t i = 0;
    if (!x->qs && !x->cm) {                                  // DELIMITER x  (a inizio riga)
        size_t j = 0;
        while (j < n && (in[j] == ' ' || in[j] == '\t')) j++;
        if (n - j > 10 && !strncasecmp(in + j, "DELIMITER", 9) && (in[j + 9] == ' ' || in[j + 9] == '\t')) {
            j += 9;
            while (j < n && (in[j] == ' ' || in[j] == '\t')) j++;
            size_t k = 0;
            while (j < n && !isspace((unsigned char)in[j]) && k < sizeof(x->delim) - 1) x->delim[k++] = in[j++];
            if (k) { x->delim[k] = '\0'; x->dl = k; }
            return;
        }
    }
    while (i < n) {
        char c = in[i];
        if (x->cm) {                                         // commento /* ... */ (anche su più righe)
            put(&x->cbuf, in + i, 1);
            i++;
            if (c == '/' && x->cbuf.n >= 4 && x->cbuf.p[x->cbuf.n - 2] == '*') comment_done(x);
            continue;
        }
        if (x->qs) {                                         // stringhe e nomi: copiati così come sono
            put(&x->text, in + i, 1);
            i++;
            if (x->esc) x->esc = false;
            else if (c == '\\' && x->qs != '`') x->esc = true;
            else if (c == x->qs) x->qs = 0;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') { x->qs = c; put(&x->text, in + i, 1); i++; continue; }
        if (c == '-' && i + 1 < n && in[i + 1] == '-') {     // commento di riga (fino al '\n', escluso)
            size_t j = i;
            while (j < n && in[j] != '\n') j++;
            put(&x->text, in + i, j - i);
            i = j;
            continue;
        }
        if (c == '/' && i + 2 < n && in[i + 1] == '*') {
            x->cm = true;
            x->cbuf.n = 0;
            put(&x->cbuf, "/*", 2);
            i += 2;
            continue;
        }
        if ((x->dl > 1 || x->delim[0] != ';') && n - i >= x->dl && !strncmp(in + i, x->delim, x->dl)) {
            puts_(&x->text, ";");
            x->semi = true;
            i += x->dl;
            continue;
        }
        if (c == ';') x->semi = true;
        put(&x->text, in + i, 1);
        i++;
    }
}

bool sqls_feed(SqlStream* x, const char* data, size_t n) {
    size_t i = 0;
    while (i < n && !x->stop) {
        const char* nl = memchr(data + i, '\n', n - i);
        if (!nl) { put(&x->line, data + i, n - i); break; }
        size_t e = (size_t)(nl - data) + 1;
        if (x->line.n) {                                     // completa la riga in attesa
            put(&x->line, data + i, e - i);
            if (x->line.oom) return false;
            prep_line(x, x->line.p, x->line.n);
            x->line.n = 0;
        } else prep_line(x, data + i, e - i);
        i = e;
        if (x->semi) split_out(x, false);
    }
    return !sqls_oom(x);
}

bool sqls_finish(SqlStream* x) {
    if (x->line.n && !x->stop) { prep_line(x, x->line.p, x->line.n); x->line.n = 0; }
    if (x->cm) comment_done(x);                              // commento mai chiuso: resta così (come prima)
    if (!x->stop) split_out(x, true);
    return !sqls_oom(x);
}

long long sqls_position(const SqlStream* x) { return x->consumed; }

static bool collect(void* ud, const char* s, size_t n) {
    Buf* out = ud;
    put(out, s, n);
    puts_(out, ";\n");
    return !out->oom;
}

char* mysql_translate(const char* sql_in, MyImportStats* st) {
    Buf out = {0};
    puts_(&out, "-- translated from a MySQL dump by SegVault\n");
    SqlStream* x = sqls_new(true, collect, &out);
    if (!x) { free(out.p); return NULL; }
    bool ok = sqls_feed(x, sql_in, strlen(sql_in)) && sqls_finish(x);
    if (st) *st = x->st;
    sqls_free(x);
    if (!ok || out.oom) { free(out.p); return NULL; }
    return out.p;
}
