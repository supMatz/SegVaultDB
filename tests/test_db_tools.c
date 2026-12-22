// Ricerca in tutto il database e panoramica delle tabelle.
#include "src/bridge/db_api.h"
#include "src/app/db_tools.h"
#include "src/app/i18n.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include "harness.h"



static void run(const char* sql) {
    QueryResult* r = db_execute(sql);
    if (!r || !r->success) printf("setup failed: %s -> %s\n", sql, r ? r->error : "null");
    db_result_free(r);
}

// cartelle della copia (IM3) rimaste nella cartella del test, che è anche $TMPDIR
static int leftover_temp(void) {
    DIR* d = opendir(".");
    int k = 0;
    for (struct dirent* e; d && (e = readdir(d));) k += !strncmp(e->d_name, "segvault-learn-", 15);
    if (d) closedir(d);
    return k;
}

static bool has_db(const char* name) {
    NameList* l = db_list_databases();
    bool f = false;
    for (int i = 0; l && i < l->count; i++) f = f || !strcasecmp(l->names[i], name);
    db_namelist_free(l);
    return f;
}

static bool open_tx(void) {
    SessionInfo* si = db_session_info();
    bool tx = si && si->in_transaction;
    if (si) db_session_free(si);
    return tx;
}

static int find_row(const QueryResult* r, int col, const char* v) {
    for (int i = 0; i < r->num_rows; i++) if (!strcmp(r->rows[i].cells[col].value, v)) return i;
    return -1;
}

int main(void) {
    i18n_set(LANG_EN);   // i messaggi controllati sotto sono quelli inglesi, qualunque sia LANG
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    if (system("rm -rf sv_tools_test && mkdir -p sv_tools_test") != 0) return 1;
    if (!db_init("sv_tools_test")) return 1;
    run("CREATE DATABASE s");
    run("USE s");
    run("CREATE TABLE cliente (id INT PRIMARY KEY, nome VARCHAR(40), citta VARCHAR(40), nato DATE)");
    run("CREATE TABLE ordine (n INT PRIMARY KEY, cliente INT, nota TEXT, totale FLOAT, FOREIGN KEY (cliente) REFERENCES cliente(id))");
    run("CREATE TABLE vuota (x INT)");
    run("CREATE INDEX ix_citta ON cliente (citta)");
    run("INSERT INTO cliente VALUES (1, 'Anna Rossi', 'Roma', '1990-05-01'), (2, 'Marco', 'Milano', NULL), (3, 'Romano', 'Torino', NULL)");
    run("INSERT INTO ordine VALUES (10, 1, 'consegna a Roma', 12.5), (11, 2, 'it''s ok', 99.0)");

    // ricerca: maiuscole indifferenti, più colonne e tabelle, chiave della riga
    int hit = 0;
    bool trunc = true;
    QueryResult* r = dbt_search("s", "ROM", 0, &hit, &trunc);
    CHECK(r && r->success && r->num_cols == 4, "search result");
    CHECK(r && r->num_rows == 3 && hit == 2 && !trunc, "rows %d tables %d", r ? r->num_rows : -1, hit);
    CHECK(r && find_row(r, 2, "Anna Rossi") < 0, "Rossi does not match ROM");
    int i = r ? find_row(r, 2, "Romano") : -1;
    CHECK(i >= 0 && !strcmp(r->rows[i].cells[0].value, "cliente") && !strcmp(r->rows[i].cells[1].value, "nome")
          && !strcmp(r->rows[i].cells[3].value, "id=3"), "Romano hit with key");
    CHECK(r && find_row(r, 2, "consegna a Roma") >= 0, "text column of another table");
    db_result_free(r);
    // numeri, date, apici
    r = dbt_search("s", "12.5", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1 && !strcmp(r->rows[0].cells[1].value, "totale"), "number column: %d", r ? r->num_rows : -1);
    db_result_free(r);
    r = dbt_search("s", "1990-05", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1 && !strcmp(r->rows[0].cells[1].value, "nato"), "date column");
    db_result_free(r);
    r = dbt_search("s", "it's", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1, "quote in the text");
    db_result_free(r);
    r = dbt_search("s", "nessuno", 0, &hit, NULL);
    CHECK(r && r->num_rows == 0 && hit == 0, "no hits");
    db_result_free(r);
    // limite
    r = dbt_search("s", "o", 2, &hit, &trunc);
    CHECK(r && r->num_rows == 2 && trunc, "limit");
    db_result_free(r);
    char* sql = dbt_search_select("s", "cliente", "a'b");
    CHECK(sql && strstr(sql, "`nome` LIKE '%a''b%' ESCAPE '!'"), "select: %s", sql ? sql : "null");
    free(sql);
    // % e _ cercati come caratteri
    run("INSERT INTO ordine VALUES (12, 3, 'sconto 100% sul_totale!', 1.0)");
    r = dbt_search("s", "100%", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1 && !strcmp(r->rows[0].cells[1].value, "nota"), "percent literal: %d", r ? r->num_rows : -1);
    db_result_free(r);
    r = dbt_search("s", "l_t", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1, "underscore literal: %d", r ? r->num_rows : -1);
    db_result_free(r);
    r = dbt_search("s", "e!", 0, &hit, NULL);
    CHECK(r && r->num_rows == 1, "escape char literal: %d", r ? r->num_rows : -1);
    db_result_free(r);
    sql = dbt_search_select("s", "cliente", "x");
    free(sql);

    // panoramica
    r = dbt_overview("s");
    CHECK(r && r->num_rows == 4, "overview rows %d", r ? r->num_rows : -1);
    i = r ? find_row(r, 0, "cliente") : -1;
    CHECK(i >= 0 && !strcmp(r->rows[i].cells[1].value, "3") && !strcmp(r->rows[i].cells[2].value, "4")
          && !strcmp(r->rows[i].cells[3].value, "id") && !strcmp(r->rows[i].cells[4].value, "1")
          && !strcmp(r->rows[i].cells[6].value, "ordine"), "cliente stats");
    i = r ? find_row(r, 0, "ordine") : -1;
    CHECK(i >= 0 && !strcmp(r->rows[i].cells[5].value, "1") && !r->rows[i].cells[6].value[0], "ordine stats");
    i = r ? find_row(r, 0, "vuota") : -1;
    CHECK(i >= 0 && r->rows[i].cells[3].is_null && !strcmp(r->rows[i].cells[1].value, "0"), "table without key");
    CHECK(r && !strcmp(r->rows[r->num_rows - 1].cells[0].value, "3 tables") && !strcmp(r->rows[r->num_rows - 1].cells[1].value, "6"), "totals");
    db_result_free(r);

    // esercizi (DI1): giusto, sbagliato, ordine, NULL, non-SELECT, mancante; la copia sigillata dà lo stesso voto
    const char* script =
        "-- @database s\n"
        "-- @exercise Clienti di Roma\n"
        "-- @expect SELECT nome FROM cliente\n"
        "-- @expect WHERE citta = 'Roma'\n"
        "select nome from cliente where citta like 'Ro%';\n"
        "-- @exercise Nomi in ordine\n"
        "-- @expect SELECT nome FROM cliente ORDER BY nome\n"
        "SELECT nome FROM cliente ORDER BY nome DESC;\n"
        "-- @exercise Senza ordine\n"
        "-- @expect SELECT id, nato FROM cliente\n"
        "SELECT id, nato FROM cliente ORDER BY id DESC\n"
        "-- @exercise NULL non e' testo\n"
        "-- @expect SELECT nato FROM cliente WHERE id = 2\n"
        "SELECT 'NULL'\n"
        "-- @exercise Niente modifiche\n"
        "-- @expect SELECT 1\n"
        "DELETE FROM cliente\n"
        "-- @exercise Vuoto\n"
        "-- @expect SELECT 1\n"
        "-- qui la risposta\n";
    int ok = -1, tot = -1;
    char gerr[400] = "";
    run("USE information_schema");
    r = dbt_grade(script, &ok, &tot, gerr, sizeof(gerr));
    CHECK(r && r->num_rows == 7 && ok == 2 && tot == 6, "grade %d/%d %s", ok, tot, gerr);
    static const char* const VERD[6] = { "correct", "wrong", "correct", "wrong", "error", "missing" };
    for (int k = 0; r && k < 6 && k < r->num_rows; k++)
        CHECK(!strcmp(r->rows[k].cells[2].value, VERD[k]), "exercise %d: %s (%s)", k + 1, r->rows[k].cells[2].value, r->rows[k].cells[3].value);
    CHECK(r && r->num_rows == 7 && !strcmp(r->rows[6].cells[2].value, "2/6") && !strcmp(r->rows[6].cells[3].value, "10/30"), "grade row");
    db_result_free(r);
    QueryResult* cnt = db_execute("SELECT COUNT(*) FROM cliente");
    CHECK(cnt && cnt->num_rows == 1 && !strcmp(cnt->rows[0].cells[0].value, "3"), "DELETE not run");
    db_result_free(cnt);

    char* sealed = dbt_seal(script, gerr, sizeof(gerr));
    CHECK(sealed && !strstr(sealed, "@expect") && strstr(sealed, "-- @hash o ") && strstr(sealed, "select nome from cliente where citta like"),
          "sealed: %s", sealed ? sealed : gerr);
    int ok2 = -1, tot2 = -1;
    r = sealed ? dbt_grade(sealed, &ok2, &tot2, gerr, sizeof(gerr)) : NULL;
    CHECK(r && ok2 == 2 && tot2 == 6, "sealed grade %d/%d", ok2, tot2);
    db_result_free(r);
    char* resealed = sealed ? dbt_seal(sealed, gerr, sizeof(gerr)) : NULL;
    CHECK(resealed && !strcmp(resealed, sealed), "sealing twice changes nothing");
    free(resealed);
    free(sealed);

    gerr[0] = '\0';
    CHECK(!dbt_grade("SELECT 1", &ok, &tot, gerr, sizeof(gerr)) && strstr(gerr, "@exercise"), "no exercises: %s", gerr);
    r = dbt_grade("-- @database s\n-- @exercise a\n-- @expect SELECT 1\nSELECT 1\n-- @exercise senza attesa\nSELECT 2\n", &ok, &tot, gerr, sizeof(gerr));
    CHECK(r && ok == 1 && tot == 1 && r->num_rows == 3 && !strcmp(r->rows[1].cells[2].value, "not graded") && !strcmp(r->rows[2].cells[3].value, "30/30"),
          "ungraded exercise left out of the grade: %d/%d", ok, tot);
    db_result_free(r);
    char* free_ex = dbt_seal("-- @database s\n-- @exercise a\n-- @expect SELECT 1\nSELECT 1\n-- @exercise senza attesa\nSELECT 2\n", gerr, sizeof(gerr));
    CHECK(free_ex && strstr(free_ex, "-- @hash o 1 1 ") == NULL && strstr(free_ex, "-- @hash u 1 1 ") && strstr(free_ex, "-- @exercise senza attesa\nSELECT 2\n"),
          "seal keeps an exercise without @expect: %s", free_ex ? free_ex : gerr);
    free(free_ex);
    r = dbt_grade("-- @exercise solo\nSELECT 2\n", &ok, &tot, gerr, sizeof(gerr));
    CHECK(r && ok == 0 && tot == 0 && !strcmp(r->rows[1].cells[3].value, "-"), "nothing graded: %d/%d", ok, tot);
    db_result_free(r);
    CHECK(!dbt_seal("-- @exercise x\n-- @expect SELECT * FROM nessuna\n", gerr, sizeof(gerr)) && strstr(gerr, "Exercise 1"), "seal error: %s", gerr);

    // un esercizio alla volta (pagina Learn): posizione della risposta nello script, verdetti, risultati
    {
        const char* sc = "-- @database s\n-- @exercise uno\n-- @expect SELECT nome FROM cliente ORDER BY id\n"
                         "select nome from cliente order by id;  \n\n"
                         "-- @exercise vuoto\n-- @expect SELECT 1\n"
                         "-- @exercise ultimo\n-- @expect SELECT COUNT(*) FROM cliente";
        int n = 0;
        char db[80];
        DbtExercise* ex = dbt_exercises_parse(sc, &n, db, sizeof(db), gerr, sizeof(gerr));
        CHECK(ex && n == 3 && !strcmp(db, "s") && ex[0].ordered && !ex[2].ordered, "parse: %d %s", n, gerr);
        if (ex && n == 3) {
            CHECK(ex[0].ans_len == 37 && !strncmp(sc + ex[0].ans_off, "select nome from cliente order by id;", ex[0].ans_len),
                  "answer span: %.*s", (int)ex[0].ans_len, sc + ex[0].ans_off);
            CHECK(ex[1].ans_len == 0 && !strncmp(sc + ex[1].ans_off, "-- @exercise ultimo", 19), "empty answer before the next exercise");
            CHECK(ex[2].ans_len == 0 && ex[2].ans_off == strlen(sc), "empty answer at the end of the script");
            QueryResult *mine = NULL, *exp = NULL;
            char det[400];
            DbtVerdict v = dbt_check_one(&ex[0], db, "SELECT nome FROM cliente ORDER BY id;\n", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_CORRECT && mine && exp && mine->num_rows == 3 && exp->num_rows == 3 && ex[0].rows == 3,
                  "check correct: %s %s", dbt_verdict_name(v), det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[0], db, "SELECT nome FROM cliente ORDER BY id DESC", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_WRONG && mine && exp && strstr(det, "Same rows, wrong order"), "check wrong order: %s", det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[0], db, "SELECT id, nome FROM cliente", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_WRONG && strstr(det, "1 columns expected, 2 returned"), "check wrong columns: %s", det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[0], db, "SELECT citta FROM cliente ORDER BY id", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_WRONG && strstr(det, "column 1 is citta, expected nome") && strstr(det, "3 missing, 3 extra"),
                  "check explains values: %s", det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[0], db, "SELECT nome FROM cliente WHERE id > 1 ORDER BY id", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_WRONG && strstr(det, "3 rows expected, 2 returned: 1 missing, 0 extra"), "check explains missing rows: %s", det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[0], db, "SELECT citta, id FROM cliente", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_WRONG && strstr(det, "1 columns expected, 2 returned; missing: nome"), "check names missing columns: %s", det);
            db_result_free(mine);
            db_result_free(exp);
            v = dbt_check_one(&ex[1], db, " -- solo un commento\n", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_MISSING && !mine && exp, "check missing: %s", dbt_verdict_name(v));
            db_result_free(exp);
            v = dbt_check_one(&ex[2], db, "DELETE FROM ordine", &mine, NULL, det, sizeof(det));
            CHECK(v == DBT_ERROR && !mine && strstr(det, "SELECT"), "check refuses changes: %s", det);
            v = dbt_check_one(&ex[2], db, "SELECT * FROM nessuna", &mine, NULL, det, sizeof(det));
            CHECK(v == DBT_ERROR && !mine && det[0], "check error: %s", det);
            v = dbt_check_one(&ex[2], "nessun_db", "SELECT 1", &mine, &exp, det, sizeof(det));
            CHECK(v == DBT_NOT_GRADED && !mine && !exp && strstr(det, "not found"), "check without database: %s", det);
        }
        dbt_exercises_free(ex, n);
        char* sl = dbt_seal(sc, gerr, sizeof(gerr));
        ex = sl ? dbt_exercises_parse(sl, &n, db, sizeof(db), gerr, sizeof(gerr)) : NULL;
        if (ex) {
            QueryResult *mine = NULL, *exp = NULL;
            char det[400];
            DbtVerdict v = dbt_check_one(&ex[2], db, "select count(*) from cliente", &mine, &exp, det, sizeof(det));
            CHECK(ex[2].sealed && v == DBT_CORRECT && mine && !exp, "sealed check: %s %s", dbt_verdict_name(v), det);
            db_result_free(mine);
        }
        CHECK(ex != NULL, "parse the sealed script: %s", gerr);
        dbt_exercises_free(ex, n);
        free(sl);
        CHECK(!dbt_exercises_parse("SELECT 1", &n, db, sizeof(db), gerr, sizeof(gerr)) && strstr(gerr, "@exercise"), "parse without exercises");
        CHECK(!strcmp(dbt_verdict_name(DBT_NOT_GRADED), "not graded") && !strcmp(dbt_verdict_name((DbtVerdict)9), "?"), "verdict names");
    }

    // piano passo per passo: una frase per passo, righe reali (ANALYZE), EXPLAIN già scritto tollerato
    r = dbt_plan_steps("explain SELECT o.n, c.nome FROM ordine o JOIN cliente c ON o.cliente = c.id WHERE c.citta = 'Roma'",
                       gerr, sizeof(gerr));
    CHECK(r && r->num_cols == 6 && !strcmp(r->col_names[2], "What happens") && !strcmp(r->col_names[5], "Actual rows"),
          "plan steps columns: %s", r ? "" : gerr);
    bool lookup = false, join = false, done = false;
    for (int k = 0; r && k < r->num_rows; k++) {
        const char* op = r->rows[k].cells[1].value;
        const char* what = r->rows[k].cells[2].value;
        if (!strcmp(op, "Index lookup")) lookup = strstr(what, "index") != NULL;
        if (strstr(op, "join")) join = strstr(what, "row") != NULL;
        if (!strcmp(op, "Result")) done = strstr(r->rows[k].cells[3].value, "1 row") != NULL;
        CHECK(what[0], "step %s has an explanation", op);
    }
    CHECK(lookup && join && done, "plan steps: lookup %d join %d result %d", lookup, join, done);
    db_result_free(r);
    CHECK(!dbt_plan_steps("SELECT * FROM nessuna", gerr, sizeof(gerr)) && gerr[0], "plan steps error");
    CHECK(!dbt_plan_steps("  EXPLAIN  ", gerr, sizeof(gerr)), "plan steps empty");
    CHECK(!dbt_plan_steps("EXPLAIN DELETE FROM ordine", gerr, sizeof(gerr)), "plan steps refuses changes");
    r = db_execute("SELECT COUNT(*) FROM ordine");
    CHECK(r && r->num_rows == 1 && !strcmp(r->rows[0].cells[0].value, "3"), "DELETE not run");
    db_result_free(r);

    // avanzamento della pagina Learn: riletto solo dove la risposta è la stessa (spazi in fondo a parte)
    {
        const char* c1 = "-- @exercise Uno\nSELECT 1;\n\n-- @exercise Due\nSELECT 2;\n";
        const char* c2 = "-- @exercise Uno\nSELECT 1;  \n-- @exercise Due\nSELECT 3;\n";
        char pdb[64], perr[128];
        int n1 = 0, n2 = 0;
        DbtExercise* a = dbt_exercises_parse(c1, &n1, pdb, sizeof(pdb), perr, sizeof(perr));
        DbtExercise* b = dbt_exercises_parse(c2, &n2, pdb, sizeof(pdb), perr, sizeof(perr));
        signed char va[2] = { DBT_CORRECT, DBT_WRONG }, vb[2] = { -1, -1 };
        const char* pf = "sv_tools_test/learn.txt";
        CHECK(a && b && n1 == 2 && n2 == 2 && dbt_course_key(a, 2) == dbt_course_key(b, 2), "course key ignores answers");
        CHECK(a && dbt_progress_save(pf, a, va, 2), "progress saved");
        CHECK(b && dbt_progress_load(pf, b, vb, 2) == 1 && vb[0] == DBT_CORRECT && vb[1] == -1,
              "progress: changed answer not restored (%d %d)", vb[0], vb[1]);
        vb[0] = vb[1] = -1;
        CHECK(a && dbt_progress_load(pf, a, vb, 2) == 2 && vb[1] == DBT_WRONG, "progress restored");
        CHECK(a && dbt_progress_load(pf, a, vb, 2) == 0, "progress keeps results already there");
        CHECK(a && dbt_progress_load("sv_tools_test/none.txt", a, vb, 2) == 0, "no progress file");
        va[1] = DBT_DATA_DIFF;
        vb[0] = vb[1] = -1;
        CHECK(a && dbt_progress_save(pf, a, va, 2) && dbt_progress_load(pf, a, vb, 2) == 2 && vb[1] == DBT_DATA_DIFF,
              "different data saved too (%d)", vb[1]);
        if (a) snprintf(a[1].title, sizeof(a[1].title), "Tre");
        CHECK(a && b && dbt_course_key(a, 2) != dbt_course_key(b, 2), "course key follows titles");
        dbt_exercises_free(a, n1);
        dbt_exercises_free(b, n2);
    }

    // confronto riga per riga (IM2): prima le mancanti, poi quelle in più, doppioni contati, il limite vale solo per la griglia
    {
        run("USE s");
        QueryResult* w = db_execute("SELECT nome FROM cliente WHERE id <= 2");
        QueryResult* g = db_execute("SELECT nome FROM cliente WHERE id >= 2");
        int m = -1, e = -1;
        QueryResult* d = w && g ? dbt_diff(w, g, 20, &m, &e) : NULL;
        CHECK(d && m == 1 && e == 1 && d->num_cols == 2 && d->num_rows == 2 && !strcmp(d->col_names[1], "nome")
              && !strcmp(d->rows[0].cells[0].value, "missing") && !strcmp(d->rows[0].cells[1].value, "Anna Rossi")
              && !strcmp(d->rows[1].cells[0].value, "extra") && !strcmp(d->rows[1].cells[1].value, "Romano"),
              "diff: %d missing, %d extra", m, e);
        db_result_free(d);
        db_result_free(w);
        db_result_free(g);
        w = db_execute("SELECT 1 FROM cliente WHERE id = 1");
        g = db_execute("SELECT 1 FROM cliente");
        d = w && g ? dbt_diff(w, g, 1, &m, &e) : NULL;
        CHECK(d && m == 0 && e == 2 && d->num_rows == 1, "diff counts duplicates, limit only on the grid: %d %d", m, e);
        db_result_free(d);
        db_result_free(g);
        g = db_execute("SELECT 1, 2");
        CHECK(w && g && !dbt_diff(w, g, 20, &m, &e) && m == 0 && e == 0, "diff needs the same columns");
        db_result_free(w);
        db_result_free(g);
    }

    // suggerimento (-- @hint): solo nelle righe prima della risposta, il sigillo lo tiene
    {
        const char* sc = "-- @database s\n-- @exercise a\n-- @hint usa COUNT\n-- @hint e FROM\n"
                         "-- @expect SELECT COUNT(*) FROM cliente\nSELECT 1\n";
        int n = 0;
        char db[80];
        DbtExercise* ex = dbt_exercises_parse(sc, &n, db, sizeof(db), gerr, sizeof(gerr));
        CHECK(ex && n == 1 && ex[0].hint && !strcmp(ex[0].hint, "usa COUNT e FROM"), "hint parsed: %s",
              ex && ex[0].hint ? ex[0].hint : "(none)");
        dbt_exercises_free(ex, n);
        char* sl = dbt_seal(sc, gerr, sizeof(gerr));
        CHECK(sl && strstr(sl, "-- @hint usa COUNT\n") && strstr(sl, "-- @hash u 1 1 ") && !strstr(sl, "@expect"),
              "seal keeps the hint: %s", sl ? sl : gerr);
        ex = sl ? dbt_exercises_parse(sl, &n, db, sizeof(db), gerr, sizeof(gerr)) : NULL;
        CHECK(ex && n == 1 && ex[0].sealed && ex[0].hint && !strcmp(ex[0].hint, "usa COUNT e FROM"), "hint after the seal");
        dbt_exercises_free(ex, n);
        char* s2 = sl ? dbt_seal(sl, gerr, sizeof(gerr)) : NULL;
        CHECK(s2 && !strcmp(s2, sl), "sealing again changes nothing: %s", s2 ? s2 : gerr);
        free(s2);
        free(sl);
        ex = dbt_exercises_parse("-- @exercise b\nSELECT 1\n-- @hint tardi\n", &n, db, sizeof(db), gerr, sizeof(gerr));
        CHECK(ex && n == 1 && !ex[0].hint, "a hint after the answer belongs to the answer");
        dbt_exercises_free(ex, n);
    }

    // esercizi che cambiano i dati (IM3): atteso e risposta girano su una copia buttata, si confronta -- @check
    {
        setenv("TMPDIR", test_enter_tmpdir(), 1);   // la cartella privata della copia nasce qui: sotto si guarda che sparisca
        run("USE s");
        const char* sc = "-- @database s\n-- @exercise ins\n"
                         "-- @expect INSERT INTO cliente VALUES (4, 'Luca', 'Bari', NULL);\n"
                         "-- @check SELECT id, nome FROM cliente ORDER BY id\n"
                         "INSERT INTO cliente (id, nome, citta) VALUES (4, 'Luca', 'Bari');\n";
        int n = 0, gok = 0, gtot = 0;
        char db[80], det[400];
        DbtExercise* ex = dbt_exercises_parse(sc, &n, db, sizeof(db), gerr, sizeof(gerr));
        CHECK(ex && n == 1 && ex[0].check && ex[0].ordered && !strcmp(db, "s"), "check parsed: %s", ex ? "" : gerr);
        QueryResult *mine = NULL, *exp = NULL;
        DbtVerdict v = ex ? dbt_check_one(&ex[0], db, ex[0].answer, &mine, &exp, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_CORRECT, "insert graded on the copy: %s %s", dbt_verdict_name(v), det);
        CHECK(mine && exp && mine->num_rows == 4 && exp->num_rows == 4 && !strcmp(mine->rows[3].cells[1].value, "Luca")
              && !strcmp(exp->rows[3].cells[1].value, "Luca"), "results readable after the copy is gone");
        db_result_free(mine);
        db_result_free(exp);
        QueryResult* c = db_execute("SELECT COUNT(*) FROM cliente");
        CHECK(c && c->success && !strcmp(c->rows[0].cells[0].value, "3"), "the original keeps its 3 rows");
        db_result_free(c);
        const char* cur = db_current_database();
        CHECK(cur && !strcmp(cur, "s") && !has_db("_svlearn_tmp") && leftover_temp() == 0,
              "back on s, copy and temporary folder gone: %s", cur ? cur : "(none)");
        QueryResult* g = dbt_grade(sc, &gok, &gtot, gerr, sizeof(gerr));
        CHECK(g && gok == 1 && gtot == 1, "whole script graded: %d/%d %s", gok, gtot, g ? "" : gerr);
        db_result_free(g);
        // SET @variabile e USE sono ammessi; la risposta può anche solo leggere
        v = ex ? dbt_check_one(&ex[0], db, "USE s;\nSET @n = 'Luca';\nINSERT INTO cliente (id, nome) VALUES (4, @n);",
                               NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_CORRECT, "USE skipped, SET @var allowed: %s %s", dbt_verdict_name(v), det);
        v = ex ? dbt_check_one(&ex[0], db, "SELECT * FROM cliente", NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG && strstr(det, "1 missing, 0 extra"), "a read changes nothing: %s %s", dbt_verdict_name(v), det);
        // istruzioni rifiutate prima di girare: il perché arriva con il numero dell'istruzione
        static const char* const bad[][2] = {
            { "INSERT INTO s.ordine VALUES (13, 1, NULL, 0);", "statement 1: an exercise works only on its own database" },
            { "SET @a = 1;\nDROP DATABASE s;", "statement 2: an exercise cannot create or drop databases" },
            { "CREATE PROCEDURE p() BEGIN DROP DATABASE s; END;", "cannot create or drop databases" },
            { "CREATE USER u;", "cannot create or drop databases and users" },
            { "SET autocommit = 0;", "SET changes only @variables" },
            { "SET @a = 1, @@autocommit = 0;", "SET changes only @variables" },
            { "GRANT SELECT ON *.* TO u;", "this statement is not allowed in an exercise" },
            { "INSERT INTO nessuna VALUES (1);", "statement 1: " },
        };
        for (size_t k = 0; ex && k < sizeof(bad) / sizeof(*bad); k++) {
            v = dbt_check_one(&ex[0], db, bad[k][0], NULL, NULL, det, sizeof(det));
            CHECK(v == DBT_ERROR && strstr(det, bad[k][1]), "refused %s -> %s %s", bad[k][0], dbt_verdict_name(v), det);
        }
        c = db_execute("SELECT (SELECT COUNT(*) FROM cliente) + (SELECT COUNT(*) FROM ordine)");
        CHECK(has_db("s") && c && c->success && !strcmp(c->rows[0].cells[0].value, "6") && !has_db("_svlearn_tmp")
              && leftover_temp() == 0, "refusals leave everything as it was: %d %s %d %d", has_db("s"),
              c && c->success && c->num_rows ? c->rows[0].cells[0].value : "?", has_db("_svlearn_tmp"), leftover_temp());
        db_result_free(c);
        // una transazione aperta: la copia la confermerebbe, quindi niente voto; una lasciata aperta dalla risposta si annulla
        run("BEGIN");
        v = ex ? dbt_check_one(&ex[0], db, ex[0].answer, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_NOT_GRADED && !strncmp(det, "finish the open transaction", 27) && open_tx(),
              "open transaction: %s %s", dbt_verdict_name(v), det);
        run("ROLLBACK");
        v = ex ? dbt_check_one(&ex[0], db, "BEGIN;\nINSERT INTO cliente (id, nome) VALUES (4, 'Luca');", NULL, NULL,
                               det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG && !open_tx(), "uncommitted work is rolled back: %s %s", dbt_verdict_name(v), det);
        v = ex ? dbt_check_one(&ex[0], db, "BEGIN;\nINSERT INTO cliente (id, nome) VALUES (4, 'Luca');\nCOMMIT;", NULL,
                               NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_CORRECT && !open_tx(), "committed work counts: %s %s", dbt_verdict_name(v), det);
        dbt_exercises_free(ex, n);
        // UPDATE sbagliato con la spiegazione, DDL con un atteso su più righe, sigillo che tiene -- @check
        const char* s2 = "-- @database s\n-- @exercise upd\n"
                         "-- @expect UPDATE cliente SET citta = 'Napoli' WHERE id = 2;\n"
                         "-- @check SELECT id, citta FROM cliente\n"
                         "UPDATE cliente SET citta = 'Napoli';\n"
                         "-- @exercise ddl\n"
                         "-- @expect CREATE TABLE premio (id INT PRIMARY KEY, cliente INT);\n"
                         "-- @expect INSERT INTO premio VALUES (1, 1);\n"
                         "-- @check SELECT id FROM premio\n"
                         "CREATE TABLE premio (\n  id INT PRIMARY KEY,\n  cliente INT\n);\nINSERT INTO premio VALUES (1, 3);\n";
        ex = dbt_exercises_parse(s2, &n, db, sizeof(db), gerr, sizeof(gerr));
        CHECK(ex && n == 2 && !ex[0].ordered && ex[1].expect && strstr(ex[1].expect, "cliente INT);"),
              "multi-line expect keeps its inner ';': %s", ex && ex[1].expect ? ex[1].expect : gerr);
        v = ex ? dbt_check_one(&ex[0], db, ex[0].answer, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG && strstr(det, "3 rows expected, 3 returned: 2 missing, 2 extra"), "update explained: %s %s",
              dbt_verdict_name(v), det);
        v = ex ? dbt_check_one(&ex[1], db, ex[1].answer, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        QueryResult* p = db_execute("SELECT 1 FROM premio");
        CHECK(v == DBT_CORRECT && p && !p->success, "DDL graded, the table stays in the copy: %s %s", dbt_verdict_name(v), det);
        db_result_free(p);
        dbt_exercises_free(ex, n);
        char* sl = dbt_seal(s2, gerr, sizeof(gerr));
        CHECK(sl && strstr(sl, "-- @check SELECT id, citta FROM cliente\n") && strstr(sl, "-- @check SELECT id FROM premio\n")
              && !strstr(sl, "@expect") && !strstr(sl, "Napoli' WHERE"), "seal keeps -- @check: %s", sl ? sl : gerr);
        ex = sl ? dbt_exercises_parse(sl, &n, db, sizeof(db), gerr, sizeof(gerr)) : NULL;
        DbtVerdict v0 = ex ? dbt_check_one(&ex[0], db, ex[0].answer, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        DbtVerdict v1 = ex ? dbt_check_one(&ex[1], db, ex[1].answer, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(ex && n == 2 && ex[0].sealed && ex[0].check && v0 == DBT_WRONG && v1 == DBT_CORRECT,
              "sealed grades match: %s %s %s", dbt_verdict_name(v0), dbt_verdict_name(v1), det);
        v0 = ex ? dbt_check_one(&ex[0], db, "UPDATE cliente SET citta = 'Napoli' WHERE nome = 'Marco'", NULL, NULL,
                                det, sizeof(det)) : DBT_ERROR;
        CHECK(v0 == DBT_CORRECT, "another right update on the sealed copy: %s %s", dbt_verdict_name(v0), det);
        dbt_exercises_free(ex, n);
        free(sl);
        CHECK(!has_db("_svlearn_tmp") && leftover_temp() == 0, "nothing left behind");
    }

    // IM4: il sigillo tiene l'impronta dei dati di partenza, con dati cambiati l'esito è "dati diversi"
    {
        const char* s3 = "-- @database s\n-- @exercise nomi\n-- @expect SELECT nome FROM cliente ORDER BY id\n"
                         "SELECT nome FROM cliente WHERE id = 1\n";
        char* sl = dbt_seal(s3, gerr, sizeof(gerr));
        const char* d0 = sl ? strstr(sl, "-- @data ") : NULL;
        CHECK(d0 && d0 < strstr(sl, "-- @exercise") && strstr(sl, " cliente\n") && strstr(sl, " ordine\n") && strstr(sl, " vuota\n"),
              "seal writes the data fingerprint: %s", sl ? sl : gerr);
        char* again = sl ? dbt_seal(sl, gerr, sizeof(gerr)) : NULL;
        CHECK(again && !strcmp(again, sl), "resealing keeps one fingerprint: %s", again ? again : gerr);
        free(again);
        char db[80], det[400];
        int n = 0;
        DbtExercise* ex = sl ? dbt_exercises_parse(sl, &n, db, sizeof(db), gerr, sizeof(gerr)) : NULL;
        CHECK(ex && n == 1 && ex[0].sealed && ex[0].data && strstr(ex[0].data, " cliente\n"), "fingerprint parsed");
        const char* bad = "SELECT nome FROM cliente WHERE id = 1";
        DbtVerdict v = ex ? dbt_check_one(&ex[0], db, bad, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG, "same data, wrong answer: %s %s", dbt_verdict_name(v), det);
        run("CREATE TABLE extra (x INT)");
        v = ex ? dbt_check_one(&ex[0], db, bad, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG, "a new table changes nothing: %s %s", dbt_verdict_name(v), det);
        run("DROP TABLE extra");
        run("INSERT INTO vuota VALUES (7)");
        v = ex ? dbt_check_one(&ex[0], db, bad, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_DATA_DIFF && strstr(det, "table vuota"), "changed data: %s %s", dbt_verdict_name(v), det);
        v = ex ? dbt_check_one(&ex[0], db, "SELECT nome FROM cliente ORDER BY id", NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_CORRECT, "right answer on changed data: %s %s", dbt_verdict_name(v), det);
        int ok3 = -1, tot3 = -1;
        QueryResult* g = dbt_grade(sl, &ok3, &tot3, gerr, sizeof(gerr));
        CHECK(g && ok3 == 0 && tot3 == 1 && !strcmp(g->rows[0].cells[2].value, "different data"),
              "different data counts as not correct: %d/%d", ok3, tot3);
        db_result_free(g);
        run("DELETE FROM vuota");
        v = ex ? dbt_check_one(&ex[0], db, bad, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_WRONG, "data back as they were: %s %s", dbt_verdict_name(v), det);
        run("DROP TABLE vuota");
        v = ex ? dbt_check_one(&ex[0], db, bad, NULL, NULL, det, sizeof(det)) : DBT_ERROR;
        CHECK(v == DBT_DATA_DIFF && strstr(det, "table vuota"), "dropped table: %s %s", dbt_verdict_name(v), det);
        run("CREATE TABLE vuota (x INT)");
        dbt_exercises_free(ex, n);
        free(sl);
    }

    db_shutdown();
    if (system("rm -rf sv_tools_test")) {}
    if (g_fail) { printf("db tools tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d db tools checks passed\n", g_tests, g_tests);
    return 0;
}
