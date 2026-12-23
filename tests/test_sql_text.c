// Test di src/app/sql_text.c: il formattatore cambia solo spazi, a capo e maiuscole delle parole chiave. La prova è il
// lexer del motore: prima e dopo la formattazione deve vedere gli stessi token. Poi l'impaginazione e la divisione
// degli script.
//   make test_sql_text && ./test_sql_text
#include "src/app/sql_text.h"
#include "src/query/lexer.h"
#include <strings.h>
#include "harness.h"

static bool same_tokens(const char* a, const char* b) {
    TokenList *x = lexer_tokenize(a), *y = lexer_tokenize(b);
    bool ok = x && y && x->count == y->count;
    for (int i = 0; ok && i < x->count; i++) {
        const char *s = x->tokens[i].text, *t = y->tokens[i].text;
        ok = x->tokens[i].type == y->tokens[i].type &&
             (x->tokens[i].type == TOK_STRING ? !strcmp(s, t) : !strcasecmp(s, t));
    }
    lexer_free(x);
    lexer_free(y);
    return ok;
}

// uscita esatta (NULL: solo stessi token e secondo passaggio senza effetto)
static void fmt(const char* q, const char* want) {
    char* f = sql_format(q, (int)strlen(q));
    CHECK(f != NULL, "sql_format NULL: %s", q);
    if (!f) return;
    CHECK(same_tokens(q, f), "token cambiati:\n  %s\n  -> %s", q, f);
    if (want) CHECK(!strcmp(f, want), "atteso:\n%s\nuscito:\n%s", want, f);
    char* g = sql_format(f, (int)strlen(f));
    CHECK(g && !strcmp(f, g), "secondo passaggio diverso:\n%s\n->\n%s", f, g ? g : "NULL");
    free(g);
    free(f);
}

static void test_meaning(void) {
    fmt("select a->'$.x', a->>'$.y' from t", "SELECT a->'$.x', a->>'$.y'\nFROM t");
    fmt("select @x, @@version, @@global.max_connections, @`a b`", "SELECT @x, @@version, @@global.max_connections, @`a b`");
    fmt("set @x := 1", "SET @x := 1");
    fmt("select * from t where a=:id and b=$1", "SELECT *\nFROM t\nWHERE a = :id\n    AND b = $1");
    fmt("select a::int, 1e-5, 2E+3, 1.5e3-1, 0x1e-5", "SELECT a::INT, 1e-5, 2E+3, 1.5e3 - 1, 0x1e - 5");
    fmt("select x'41', b'01', N'z'", "SELECT x'41', b'01', N'z'");
    fmt("select 1 # commento a=b\n, 2", NULL);
    fmt("# solo commento a=b\nselect 1", "# solo commento a=b\nSELECT 1");
    fmt("select \"a\"\"b\", `a``b`, 'a''b', 'a\\'b'", "SELECT \"a\"\"b\", `a``b`, 'a''b', 'a\\'b'");
    fmt("select `a\\`, 1 from t", "SELECT `a\\`, 1\nFROM t");
    fmt("/*!40101 SET NAMES utf8 */;", "/*!40101 SET NAMES utf8 */;");
    fmt("create table t(a int) /*!50100 engine=InnoDB */", NULL);
    fmt("/*!40101 set a='*/' */; select 1", NULL);
    fmt("/*!40101 non chiuso", NULL);
    fmt("create user 'u'@'h' identified by 'p'", NULL);
    fmt("grant all on *.* to 'u'@localhost", NULL);
    fmt("select !a, ~b, -c, - -1, a- -1, a-1, 3-+2 from t", NULL);
    fmt("select a<=>b, a!=-1, a<<2, a>>1, a||b, a&&b, a^b, a%2, a/2, a<>b", NULL);
    fmt("select t.`a`, t.a, db.t.*, .5, count(*) from db.t", NULL);
    fmt("select 'non chiusa", NULL);
    fmt("select a from t -- fine\nwhere b=1 /* nota */ and c=2", NULL);
    fmt("insert into t values (1,-2),(3,'x;y') on duplicate key update a=values(a)",
        "INSERT INTO t\nVALUES (1, -2), (3, 'x;y') ON duplicate KEY UPDATE a = VALUES(a)");
    fmt("select left(a,2), right(b,1) from t", "SELECT LEFT(a, 2), RIGHT(b, 1)\nFROM t");
    fmt("lbl: loop leave lbl; end loop", NULL);
    fmt("select case when a then b else c end from t limit 5 offset 2", NULL);
    fmt("select à, città from è", "SELECT à, città\nFROM è");
}

static void test_layout(void) {
    fmt("select a,b from t left join u on t.id=u.id and u.k between 1 and 2 where a=1 or b=2 group by a having count(*)>1 order by a limit 3",
        "SELECT a, b\nFROM t\nLEFT JOIN u ON t.id = u.id\n    AND u.k BETWEEN 1 AND 2\nWHERE a = 1\n    OR b = 2\n"
        "GROUP BY a\nHAVING COUNT(*) > 1\nORDER BY a\nLIMIT 3");
    fmt("create table t(id int primary key,p decimal(10,2))",
        "CREATE TABLE t (\n    id INT PRIMARY KEY,\n    p DECIMAL(10, 2)\n)");
    fmt("select 1;select 2;\n", "SELECT 1;\n\nSELECT 2;\n");
    fmt("select a from t where a in (select b from u where c=1 and d=2)",
        "SELECT a\nFROM t\nWHERE a IN (SELECT b FROM u WHERE c = 1 AND d = 2)");
    fmt("-- From And\nselect 'from  and'", "-- From And\nSELECT 'from  and'");
    fmt("", "");
    g_sql_format_indent = 2;
    g_sql_format_lower = true;
    fmt("SELECT A FROM T WHERE X=1 AND Y=2", "select A\nfrom T\nwhere X = 1\n  and Y = 2");
    g_sql_format_indent = 4;
    g_sql_format_lower = false;
}

static int split(const char* s, SqlRange* r) { return sql_split(s, (int)strlen(s), r, 8); }

static void test_split(void) {
    SqlRange r[8];
    CHECK(split("a;b;c", r) == 3, "tre istruzioni");
    CHECK(split("select ';' ; select \";\"", r) == 2, "';' nelle stringhe");
    CHECK(split("select `a\\`; select 2", r) == 2, "la barra nei backtick non è un escape");
    CHECK(split("select \"a\"\";\"; select 2", r) == 2, "virgolette raddoppiate");
    CHECK(split("select 1 -- ;\n; # ;\nselect 2 /* ; */", r) == 2, "';' nei commenti");
    CHECK(split("create trigger x before insert on t for each row begin set @a=1; set @b=2; end; select 1", r) == 2, "corpo di trigger");
    const char* s = "select 1;  -- c\n select 2;";
    CHECK(sql_statement_at(s, (int)strlen(s), 20, &r[0]) && r[0].code_start == 17 && r[0].end == 25 && r[0].end_semi == 26,
          "statement sotto il cursore: %d %d %d", r[0].code_start, r[0].end, r[0].end_semi);
    CHECK(sql_statement_from(s, (int)strlen(s), 0, 20, &r[1]) == 1 && r[1].code_start == 17, "da un punto prima");
    CHECK(sql_statement_from(s, (int)strlen(s), 10, 20, &r[1]) == -1, "finestra troppo corta");
    CHECK(!sql_statement_at("  -- niente", 11, 3, &r[0]), "solo commenti");
}

static void test_words(void) {
    CHECK(sql_classify_word("select", 6) == SQL_WORD_KEYWORD && sql_classify_word("pippo", 5) == SQL_WORD_IDENT, "classi");
    SqlWordKind kinds[] = { SQL_WORD_KEYWORD, SQL_WORD_TYPE, SQL_WORD_FUNC, SQL_WORD_LITERAL };
    for (int k = 0; k < 4; k++) {
        const char* const* w = NULL;
        int n = sql_word_list(kinds[k], &w), wrong = 0;
        for (int i = 0; i < n; i++) wrong += sql_classify_word(w[i], (int)strlen(w[i])) == SQL_WORD_IDENT;
        CHECK(n > 0 && w && !wrong, "elenco %d: %d parole, %d non riconosciute", k, n, wrong);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    alarm(5);                      // un ciclo infinito del formattatore bloccava la GUI
    test_split();
    test_words();
    test_layout();
    test_meaning();
    return test_summary("sql_text");
}
