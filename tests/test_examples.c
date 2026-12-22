// Esegue gli script di examples/ come farebbe l'editor (stesso split in statement):
// ogni statement deve riuscire, tranne quelli preceduti da un commento "errore atteso".
//   ./test_examples            controlla
//   ./test_examples -v         mostra anche i risultati
#include "src/bridge/db_api.h"
#include "src/app/sql_text.h"
#include "src/app/db_tools.h"
#include "src/app/i18n.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SV_HARNESS_TMP_ONLY
#include "harness.h"

static char* read_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = '\0';
    fclose(f);
    return b;
}

// un corso a marcatori (IM5): sigillato, ogni risposta di riferimento deve risultare corretta e con righe
static int grade_course(const char* file, const char* text, int* total, int want) {
    char err[256] = "", db[128] = "", db2[128] = "", det[512] = "";
    int n = 0, m = 0, fails = 0;
    char* sealed = dbt_seal(text, err, sizeof(err));
    if (!sealed) { printf("FAIL %s: seal: %s\n", file, err); return 1; }
    DbtExercise* orig = dbt_exercises_parse(text, &n, db, sizeof(db), err, sizeof(err));
    DbtExercise* ex = dbt_exercises_parse(sealed, &m, db2, sizeof(db2), err, sizeof(err));
    if (!orig || !ex || n != m || (want && n != want)) {
        printf("FAIL %s: %d exercises, %d sealed, %d expected %s\n", file, n, m, want, err);
        fails++;
    } else for (int i = 0; i < n; i++) {
        (*total)++;
        DbtVerdict v = dbt_check_one(&ex[i], db2, orig[i].expect, NULL, NULL, det, sizeof(det));
        if (v != DBT_CORRECT || ex[i].rows <= 0 || !ex[i].sealed) {
            printf("FAIL %s exercise %d \"%s\": %s, %d rows %s\n", file, i + 1, ex[i].title, dbt_verdict_name(v),
                   ex[i].rows, det);
            fails++;
        }
    }
    dbt_exercises_free(orig, n);
    dbt_exercises_free(ex, m);
    free(sealed);
    return fails;
}

int main(int argc, char** argv) {
    bool verbose = argc > 1 && !strcmp(argv[1], "-v");
    i18n_set(LANG_EN);
    test_enter_tmpdir();                                  // cartella privata (CR-M9); gli esempi dal sorgente
    const char* files[] = { "examples/01_universita.sql", "examples/02_query_bd1.sql", "examples/03_vincoli.sql",
                            "examples/04_bd2_ottimizzazione.sql", "examples/05_bd2_transazioni_trigger.sql", "examples/06_negozio.sql",
                            "examples/07_noleggio.sql" };
    if (system("rm -rf sv_examples_test && mkdir -p sv_examples_test") != 0) return 1;
    if (!db_init("sv_examples_test")) { printf("FAIL: db_init\n"); return 1; }
    int total = 0, failed = 0;
    for (size_t f = 0; f < sizeof(files) / sizeof(files[0]); f++) {
        char* text = read_file(test_src(files[f]));
        if (!text) { printf("FAIL: cannot read %s\n", files[f]); failed++; continue; }
        int len = (int)strlen(text);
        SqlRange* r = malloc(sizeof(SqlRange) * (size_t)(len + 2));
        int n = sql_split(text, len, r, len + 2);
        for (int i = 0; i < n; i++) {
            if (!r[i].has_code) continue;
            char* stmt = strndup(text + r[i].code_start, (size_t)(r[i].end - r[i].code_start));
            char* lead = strndup(text + r[i].start, (size_t)(r[i].code_start - r[i].start));
            // "errore atteso" nell'ultima riga di commento prima dello statement
            char* last = lead + strlen(lead);
            while (last > lead && (last[-1] == '\n' || last[-1] == ' ' || last[-1] == '\r')) last--;
            *last = '\0';
            char* nl = strrchr(lead, '\n');
            bool expect_err = strstr(nl ? nl : lead, "errore atteso") != NULL;
            QueryResult* q = db_execute(stmt);
            bool ok = q && q->success;
            total++;
            if (ok == expect_err) {
                failed++;
                printf("FAIL %s: %s\n   %s\n", files[f], stmt, ok ? "succeeded but an error was expected" : (q ? q->error : "null"));
            } else if (verbose) {
                printf("\n> %s\n", stmt);
                if (!ok) printf("  (errore atteso) %s\n", q->error);
                else if (q->num_cols) {
                    for (int k = 0; k < q->num_rows && k < 12; k++) {
                        printf("  ");
                        for (int c = 0; c < q->num_cols; c++) printf("%s%s", c ? " | " : "", q->rows[k].cells[c].value);
                        printf("\n");
                    }
                    if (q->num_rows > 12) printf("  ... (%d rows)\n", q->num_rows);
                } else printf("  OK (%lld)\n", q->rows_affected);
            }
            db_result_free(q);
            free(stmt);
            free(lead);
        }
        free(r);
        if (strstr(text, "-- @exercise"))                 // corretto subito: 02 e 03 vedono i dati di 01
            failed += grade_course(files[f], text, &total, strstr(files[f], "02_") ? 36 : 0);
        free(text);
    }
    db_shutdown();
    if (system("rm -rf sv_examples_test") != 0) { /* nulla */ }
    printf("%s: %d/%d example statements behaved as documented\n", failed ? "FAIL" : "OK", total - failed, total);
    return failed ? 1 : 0;
}
