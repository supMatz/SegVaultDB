// Diagramma dello schema: relazioni lette dal catalogo, SQL delle azioni eseguito sul motore, posizioni e layout.
#include "src/bridge/db_api.h"
#include "src/app/schema_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "harness.h"

static int meet(const SmTable* a, const SmTable* b, int gap) {
    return a->x < b->x + b->w + gap && b->x < a->x + a->w + gap && a->y < b->y + b->h + gap && b->y < a->y + a->h + gap;
}



static bool exec_all(const char* sql, char* err, size_t n) {
    char* copy = strdup(sql);
    bool ok = true;
    for (char* p = copy; p && ok; ) {
        char* e = strstr(p, ";\n");
        if (e) *e = '\0';
        QueryResult* r = db_execute(p);
        if (!r || !r->success) { snprintf(err, n, "%.150s -> %.200s", p, r ? r->error : "null"); ok = false; }
        db_result_free(r);
        p = e ? e + 2 : NULL;
    }
    free(copy);
    return ok;
}

static void run(const char* sql) {
    QueryResult* r = db_execute(sql);
    if (!r || !r->success) printf("setup failed: %s -> %s\n", sql, r ? r->error : "null");
    db_result_free(r);
}

static int rel_between(const SchemaModel* m, const char* child, const char* parent) {
    for (int k = 0; k < m->nr; k++)
        if (!strcmp(m->t[m->r[k].child].name, child) && !strcmp(m->t[m->r[k].parent].name, parent)) return k;
    return -1;
}

int main(void) {
    test_enter_tmpdir();                                  // cartella privata (CR-M9)
    const char* dir = "sv_schema_test";
    if (system("rm -rf sv_schema_test && mkdir -p sv_schema_test") != 0) return 1;
    if (!db_init(dir)) return 1;
    run("CREATE DATABASE u");
    run("USE u");
    run("CREATE TABLE studente (matricola INT PRIMARY KEY, nome VARCHAR(50) NOT NULL)");
    run("CREATE TABLE corso (id INT PRIMARY KEY AUTO_INCREMENT, titolo VARCHAR(80))");
    run("CREATE TABLE esame (studente INT NOT NULL, corso INT, voto INT, PRIMARY KEY (studente, corso), "
        "FOREIGN KEY (studente) REFERENCES studente(matricola), FOREIGN KEY (corso) REFERENCES corso(id) ON DELETE CASCADE)");
    run("CREATE TABLE tessera (matricola INT PRIMARY KEY, FOREIGN KEY (matricola) REFERENCES studente(matricola))");
    char err[400];

    SchemaModel m;
    CHECK(sm_load(&m, "u") && m.nt == 4 && m.nr == 3, "load: %d tables %d rels", m.nt, m.nr);
    int k = rel_between(&m, "esame", "studente");
    CHECK(k >= 0 && !m.r[k].optional && !m.r[k].one_to_one, "esame -> studente (1,1) / N");
    CHECK(m.t[sm_find(&m, "esame")].link, "esame is a relationship (key = both foreign keys)");
    k = rel_between(&m, "esame", "corso");
    CHECK(k >= 0 && !strcmp(m.r[k].on_delete, "CASCADE"), "on delete cascade");
    k = rel_between(&m, "tessera", "studente");
    CHECK(k >= 0 && m.r[k].one_to_one, "tessera is one-to-one");
    int e = sm_find(&m, "esame");
    CHECK(e >= 0 && m.t[e].cols[sm_col(&m.t[e], "corso")].fk && !m.t[e].cols[sm_col(&m.t[e], "voto")].fk, "fk flags");

    // query builder: studente + corso passano per esame (collegamento); colonna riferita = matricola
    run("INSERT INTO studente VALUES (1, 'Ada')");
    run("INSERT INTO corso VALUES (7, 'Basi di dati')");
    run("INSERT INTO esame VALUES (1, 7, 30)");
    m.t[sm_find(&m, "corso")].pick = true;
    char* q = sm_select_sql(&m, sm_find(&m, "studente"), err, sizeof(err));
    CHECK(q && strstr(q, "FROM `studente`\nJOIN `esame` ON `esame`.`studente` = `studente`.`matricola`")
          && strstr(q, "JOIN `corso` ON `esame`.`corso` = `corso`.`id`") && !strstr(q, "`esame`.`voto`")
          && strstr(q, "`corso`.`titolo`"), "select via link table: %s", q ? q : err);
    CHECK(q && exec_all(q, err, sizeof(err)), "select runs: %s", err);
    free(q);
    m.t[e].pick = true;                                  // scelta anche lei: le sue colonne compaiono
    q = sm_select_sql(&m, sm_find(&m, "corso"), err, sizeof(err));
    CHECK(q && strstr(q, "FROM `corso`") && strstr(q, "`esame`.`voto`") && exec_all(q, err, sizeof(err)), "select 3 tables: %s", q ? q : err);
    free(q);
    m.t[sm_find(&m, "tessera")].pick = true;             // tessera -> studente, aggiunta dopo
    q = sm_select_sql(&m, sm_find(&m, "tessera"), err, sizeof(err));
    CHECK(q && strstr(q, "FROM `tessera`") && exec_all(q, err, sizeof(err)), "select from child: %s", q ? q : err);
    free(q);
    sm_free(&m);
    run("CREATE TABLE sola (x INT)");
    sm_load(&m, "u");
    m.t[sm_find(&m, "studente")].pick = true;
    CHECK(!sm_select_sql(&m, sm_find(&m, "sola"), err, sizeof(err)) && strstr(err, "not linked"), "unlinked: %s", err);
    run("DROP TABLE sola");
    run("DELETE FROM esame");
    run("DELETE FROM studente");
    run("DELETE FROM corso");
    sm_free(&m);
    CHECK(sm_load(&m, "nope") == false, "unknown database");

    // layout: i genitori a sinistra delle figlie
    sm_load(&m, "u");
    for (int i = 0; i < m.nt; i++) { m.t[i].w = 160; m.t[i].h = 100; }
    sm_auto_layout(&m, true, 110, 50);
    CHECK(m.t[sm_find(&m, "studente")].x < m.t[sm_find(&m, "esame")].x
          && m.t[sm_find(&m, "corso")].x < m.t[sm_find(&m, "esame")].x, "parents left of children");
    for (int i = 0; i < m.nt; i++)
        for (int j = 0; j < i; j++) {
            const SmTable *a = &m.t[i], *b = &m.t[j];
            bool overlap = a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
            CHECK(!overlap, "%s overlaps %s", a->name, b->name);
        }

    // posizioni salvate e rilette
    m.t[0].x = 777; m.t[0].y = 333;
    CHECK(sm_save_positions(&m, "sv_schema_test/pos.txt"), "save positions");
    SchemaModel m2;
    sm_load(&m2, "u");
    CHECK(sm_load_positions(&m2, "sv_schema_test/pos.txt"), "load positions");
    int i0 = sm_find(&m2, m.t[0].name);
    CHECK(m2.t[i0].placed && m2.t[i0].x == 777 && m2.t[i0].y == 333, "position restored");
    char moved[64];
    snprintf(moved, sizeof(moved), "%.63s", m.t[0].name);
    sm_free(&m2);

    // tabella nuova: posizionata accanto alle altre senza spostarle
    run("CREATE TABLE aula (id INT PRIMARY KEY, nome VARCHAR(20))");
    sm_free(&m);
    sm_load(&m, "u");
    sm_load_positions(&m, "sv_schema_test/pos.txt");
    for (int i = 0; i < m.nt; i++) { m.t[i].w = 160; m.t[i].h = 100; }
    int au = sm_find(&m, "aula");
    CHECK(!m.t[au].placed, "new table not placed");
    sm_auto_layout(&m, false, 110, 50);
    CHECK(m.t[au].placed && m.t[sm_find(&m, moved)].x == 777, "new table placed, others kept");

    // relazione con una colonna nuova: corso -> aula
    char* sql = sm_relation_sql(&m, sm_find(&m, "corso"), "", au, err, sizeof(err));
    CHECK(sql && strstr(sql, "ADD COLUMN `aula_id` INT") && strstr(sql, "REFERENCES `aula` (`id`)"), "new column fk: %s", sql ? sql : err);
    CHECK(sql && exec_all(sql, err, sizeof(err)), "runs: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    k = rel_between(&m, "corso", "aula");
    CHECK(k >= 0 && m.r[k].optional, "corso -> aula optional");

    // relazione da una colonna esistente; doppione rifiutato
    run("CREATE TABLE prenotazione (id INT PRIMARY KEY, chi INT)");
    sm_free(&m);
    sm_load(&m, "u");
    sql = sm_relation_sql(&m, sm_find(&m, "prenotazione"), "chi", sm_find(&m, "studente"), err, sizeof(err));
    CHECK(sql && strstr(sql, "FOREIGN KEY (`chi`) REFERENCES `studente` (`matricola`)") && exec_all(sql, err, sizeof(err)), "existing column: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    CHECK(!sm_relation_sql(&m, sm_find(&m, "prenotazione"), "chi", sm_find(&m, "studente"), err, sizeof(err)) && strstr(err, "already"),
          "duplicate fk refused: %s", err);
    CHECK(!sm_relation_sql(&m, sm_find(&m, "studente"), "nome", sm_find(&m, "esame"), err, sizeof(err)) && strstr(err, "2 columns"),
          "single column to composite key refused: %s", err);
    // la colonna nuova non ripete un nome esistente
    sql = sm_relation_sql(&m, sm_find(&m, "corso"), "", sm_find(&m, "aula"), err, sizeof(err));
    CHECK(sql && strstr(sql, "`aula_id_2`"), "unique column name: %s", sql ? sql : err);
    free(sql);

    // obbligatoria / facoltativa
    k = rel_between(&m, "prenotazione", "studente");
    sql = sm_relation_required_sql(&m, k, true);
    CHECK(sql && exec_all(sql, err, sizeof(err)), "set required: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    CHECK(!m.r[rel_between(&m, "prenotazione", "studente")].optional, "now (1,1)");

    // relazione eliminata
    sql = sm_drop_relation_sql(&m, rel_between(&m, "prenotazione", "studente"), false);
    CHECK(sql && exec_all(sql, err, sizeof(err)), "drop relation: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    CHECK(rel_between(&m, "prenotazione", "studente") < 0, "relation gone");

    // relazione verso una chiave composta: una colonna nuova per ogni colonna della chiave
    run("CREATE TABLE ricorso (id INT PRIMARY KEY, motivo VARCHAR(40))");
    sm_free(&m);
    sm_load(&m, "u");
    sql = sm_relation_sql(&m, sm_find(&m, "ricorso"), "", sm_find(&m, "esame"), err, sizeof(err));
    CHECK(sql && strstr(sql, "`esame_studente`") && strstr(sql, "`esame_corso`")
          && strstr(sql, "REFERENCES `esame` (`studente`, `corso`)"), "composite fk: %s", sql ? sql : err);
    CHECK(sql && exec_all(sql, err, sizeof(err)), "composite fk runs: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    k = rel_between(&m, "ricorso", "esame");
    CHECK(k >= 0 && m.r[k].ncols == 2, "composite relation loaded");
    // eliminata con le sue colonne
    CHECK(sm_droppable_column(&m, k, 0) && sm_droppable_column(&m, k, 1), "columns droppable");
    sql = sm_drop_relation_sql(&m, k, true);
    CHECK(sql && strstr(sql, "DROP COLUMN `esame_studente`") && exec_all(sql, err, sizeof(err)), "drop with columns: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    int ri = sm_find(&m, "ricorso");
    CHECK(rel_between(&m, "ricorso", "esame") < 0 && sm_col(&m.t[ri], "esame_corso") < 0 && m.t[ri].ncols == 2, "columns gone");
    // la chiave primaria della figlia non si elimina con la relazione
    k = rel_between(&m, "tessera", "studente");
    CHECK(!sm_droppable_column(&m, k, 0), "pk column kept");

    // molti-a-molti: tabella di collegamento
    char link[64];
    sql = sm_many_to_many_sql(&m, sm_find(&m, "studente"), sm_find(&m, "aula"), link, sizeof(link), err, sizeof(err));
    CHECK(sql && !strcmp(link, "studente_aula") && strstr(sql, "`studente_matricola` INT NOT NULL") && strstr(sql, "`aula_id` INT NOT NULL")
          && strstr(sql, "PRIMARY KEY (`studente_matricola`, `aula_id`)"), "n:m sql: %s", sql ? sql : err);
    CHECK(sql && exec_all(sql, err, sizeof(err)), "n:m runs: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    CHECK(rel_between(&m, "studente_aula", "studente") >= 0 && rel_between(&m, "studente_aula", "aula") >= 0, "n:m relations");
    CHECK(m.t[sm_find(&m, "studente_aula")].link && !m.t[sm_find(&m, "studente")].link && !m.t[sm_find(&m, "tessera")].link, "link table recognised");
    run("INSERT INTO aula VALUES (1, 'A1')");
    run("INSERT INTO studente VALUES (1, 'Anna')");
    run("INSERT INTO studente_aula VALUES (1, 1)");
    QueryResult* r = db_execute("INSERT INTO studente_aula VALUES (1, 1)");
    CHECK(r && !r->success && strstr(r->error, "Duplicate"), "n:m pair unique: %s", r ? r->error : "");
    db_result_free(r);
    r = db_execute("INSERT INTO studente_aula VALUES (1, 99)");
    CHECK(r && !r->success && strstr(r->error, "oreign"), "n:m foreign key enforced: %s", r ? r->error : "");
    db_result_free(r);
    // auto-relazione molti-a-molti (es. propedeuticità tra corsi)
    sql = sm_many_to_many_sql(&m, sm_find(&m, "corso"), sm_find(&m, "corso"), link, sizeof(link), err, sizeof(err));
    CHECK(sql && strstr(sql, "`corso_id`") && strstr(sql, "`corso_id_2`") && exec_all(sql, err, sizeof(err)), "self n:m: %s", sql ? sql : err);
    free(sql);
    // nome libero se la tabella esiste già
    sm_free(&m);
    sm_load(&m, "u");
    sql = sm_many_to_many_sql(&m, sm_find(&m, "studente"), sm_find(&m, "aula"), link, sizeof(link), err, sizeof(err));
    CHECK(sql && !strcmp(link, "studente_aula_2"), "link name taken: %s", link);
    free(sql);

    // stato della vista conservato nel file delle posizioni
    snprintf(m.view, sizeof(m.view), "v 1 0.800 -10.0 20.0");
    sm_save_positions(&m, "sv_schema_test/pos2.txt");
    sm_free(&m);
    sm_load(&m, "u");
    sm_load_positions(&m, "sv_schema_test/pos2.txt");
    CHECK(!strcmp(m.view, "v 1 0.800 -10.0 20.0"), "view line: '%s'", m.view);

    // tabella riferita da altre: prima le loro chiavi esterne, poi il DROP
    sql = sm_drop_table_sql(&m, sm_find(&m, "studente"));
    CHECK(sql && exec_all(sql, err, sizeof(err)), "drop referenced table: %s", err);
    free(sql);
    sm_free(&m);
    sm_load(&m, "u");
    CHECK(sm_find(&m, "studente") < 0 && rel_between(&m, "esame", "studente") < 0 && sm_find(&m, "esame") >= 0, "table dropped");
    sm_free(&m);

    // tabella larga (come quelle importate da XAMPP): tutte le colonne nel diagramma, non solo le prime 64
    {
        char ddl[4096];
        int n = snprintf(ddl, sizeof(ddl), "CREATE TABLE larga (id INT PRIMARY KEY");
        for (int c = 1; c < 100; c++) n += snprintf(ddl + n, sizeof(ddl) - (size_t)n, ", c%d INT", c);
        snprintf(ddl + n, sizeof(ddl) - (size_t)n, ")");
        run("CREATE DATABASE w");
        run("USE w");
        run(ddl);
        SchemaModel wm;
        CHECK(sm_load(&wm, "w") && wm.nt == 1, "wide db loaded");
        CHECK(wm.nt == 1 && wm.t[0].ncols == 100 && !strcmp(wm.t[0].cols[99].name, "c99") && wm.t[0].cols[0].pk,
              "all 100 columns in the diagram: %d", wm.nt ? wm.t[0].ncols : -1);
        sm_free(&wm);
    }

    // 600 tabelle senza chiavi esterne (tutte al livello 0): il layout le dispone tutte (P3.11: oltre 512 restavano in (0,0))
    {
        run("CREATE DATABASE tante");
        run("USE tante");
        for (int i = 0; i < 600; i++) { char sq[80]; snprintf(sq, sizeof(sq), "CREATE TABLE t%03d (id INT PRIMARY KEY)", i); run(sq); }
        SchemaModel tm;
        CHECK(sm_load(&tm, "tante") && tm.nt == 600, "600 tables loaded: %d", tm.nt);
        for (int i = 0; i < tm.nt; i++) { tm.t[i].w = 120; tm.t[i].h = 60; }
        sm_auto_layout(&tm, true, 40, 20);
        int unplaced = 0, overlaps = 0;
        for (int i = 0; i < tm.nt; i++) {
            unplaced += !tm.t[i].placed;
            if (i && tm.t[i].x == tm.t[0].x && tm.t[i].y == tm.t[0].y) overlaps++;
        }
        CHECK(unplaced == 0 && overlaps == 0, "all 600 tables placed: %d unplaced, %d on top of the first", unplaced, overlaps);
        sm_free(&tm);
    }

    // DS3: componenti affiancate (la più grande a sinistra), isolate in fondo, sovrapposizioni risolte
    {
        run("CREATE DATABASE comp");
        run("USE comp");
        run("CREATE TABLE a1 (id INT PRIMARY KEY)");
        run("CREATE TABLE a2 (id INT PRIMARY KEY, a INT, FOREIGN KEY (a) REFERENCES a1(id))");
        run("CREATE TABLE b1 (id INT PRIMARY KEY)");
        run("CREATE TABLE b2 (id INT PRIMARY KEY, b INT, FOREIGN KEY (b) REFERENCES b1(id))");
        run("CREATE TABLE b3 (id INT PRIMARY KEY, b INT, FOREIGN KEY (b) REFERENCES b2(id))");
        run("CREATE TABLE i1 (id INT PRIMARY KEY)");
        run("CREATE TABLE i2 (id INT PRIMARY KEY)");
        SchemaModel cm;
        CHECK(sm_load(&cm, "comp") && cm.nt == 7, "components db loaded");
        for (int i = 0; i < cm.nt; i++) { cm.t[i].w = 120 + 10 * i; cm.t[i].h = 60 + 15 * i; }
        sm_auto_layout(&cm, true, 40, 20);
        #define X0(n) cm.t[sm_find(&cm, n)].x
        #define X1(n) (cm.t[sm_find(&cm, n)].x + cm.t[sm_find(&cm, n)].w)
        CHECK(X0("b1") < X0("b2") && X0("b2") < X0("b3") && X0("a1") < X0("a2"), "parents left of children");
        CHECK(X1("b3") < X0("a1") && X1("b1") < X0("a1"), "bigger component on the left");
        CHECK(X0("i1") > X1("a2") && X0("i2") > X1("a2"), "isolated tables last");
        int ov = 0;
        for (int i = 0; i < cm.nt; i++) for (int j = 0; j < i; j++) ov += meet(&cm.t[i], &cm.t[j], 0);
        CHECK(ov == 0, "no overlaps after layout: %d", ov);
        int kb = sm_find(&cm, "b1"), u = sm_find(&cm, "a1");
        cm.t[kb].x = cm.t[u].x + 5; cm.t[kb].y = cm.t[u].y + 5;       // b1 trascinata sopra a1
        int kx = cm.t[kb].x, ky = cm.t[kb].y;
        CHECK(sm_resolve_overlaps(&cm, kb, 20) > 0, "overlap resolved by moving");
        ov = 0;
        for (int i = 0; i < cm.nt; i++) for (int j = 0; j < i; j++) ov += meet(&cm.t[i], &cm.t[j], 19);
        CHECK(ov == 0 && cm.t[kb].x == kx && cm.t[kb].y == ky && cm.t[u].y >= ky + cm.t[kb].h + 20,
              "dragged table kept, the one below moved down: %d", ov);
        CHECK(sm_resolve_overlaps(&cm, -1, 20) == 0, "nothing left to move");
        #undef X0
        #undef X1
        sm_free(&cm);
    }

    db_shutdown();
    if (system("rm -rf sv_schema_test")) {}
    if (g_fail) { printf("schema model tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d schema model checks passed\n", g_tests, g_tests);
    return 0;
}
