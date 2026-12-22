/*
SCOPO: strumenti sul database intero, senza GUI (come la ricerca e la panoramica di phpMyAdmin):
       - ricerca di un testo in tutte le colonne di tutte le tabelle: un risultato con una riga
         per ogni valore trovato (tabella, colonna, valore, chiave della riga)
       - panoramica: una riga per tabella con righe, colonne, chiave, indici, relazioni e spazio
       I risultati sono QueryResult da mostrare nella griglia (liberati con db_result_free).
       Da chiamare con il motore libero; le query usano il database corrente (USE prima).
*/
#ifndef DB_TOOLS_H
#define DB_TOOLS_H

#include "../bridge/db_api.h"

// SELECT * FROM `table` WHERE <ogni colonna> LIKE '%needle%' ESCAPE '!' (% e _ del testo valgono per sé;
// malloc'd; NULL se la tabella non esiste)
char* dbt_search_select(const char* db, const char* table, const char* needle);

// ricerca senza distinzione tra maiuscole e minuscole; limit = valori al massimo (0 = 1000).
// tables_hit: tabelle con almeno un valore trovato; truncated: superato il limite
QueryResult* dbt_search(const char* db, const char* needle, int limit, int* tables_hit, bool* truncated);

QueryResult* dbt_overview(const char* db);

// funzione che esegue gli statement (NULL = db_execute): la GUI passa la sua, che non blocca la finestra
void dbt_set_exec(QueryResult* (*fn)(const char* sql));

// esercizi: righe "-- @exercise titolo", poi "-- @expect SELECT ..." (o "-- @hash" sigillato), poi la risposta.
// "-- @database nome" prima del primo esercizio fa USE. Griglia #/Exercise/Result/Detail + riga Grade; NULL + err
QueryResult* dbt_grade(const char* script, int* correct, int* total, char* err, size_t errn);
// copia per gli studenti: ogni @expect diventa "-- @hash" (impronta del risultato); malloc'd, NULL + err
char* dbt_seal(const char* script, char* err, size_t errn);

// un esercizio dello script, per la pagina Learn che li corregge uno alla volta
typedef struct {
    char title[160];
    char* expect;            // query attesa (malloc) o NULL se sigillata
    bool sealed, ordered;
    int rows, cols;          // del risultato atteso (dopo il sigillo o dopo dbt_check_one)
    unsigned long long hash;
    char* answer;            // testo dello studente (malloc), "" se manca
    const char* head;        // inizio della riga "-- @exercise" nello script passato
    size_t ans_off, ans_len; // la risposta nello script, senza gli spazi e gli a capo finali
    char* hint;              // "-- @hint" (malloc) o NULL: la pagina Learn lo mostra dopo il secondo errore
    char* check;             // "-- @check SELECT" (malloc) o NULL: con questo expect e risposta cambiano i dati di una copia (IM3)
    char* data;              // "-- @data" del sigillo, "<impronta> <tabella>\n" per tabella (malloc) o NULL (IM4)
} DbtExercise;
// NULL + err se lo script non ha esercizi; *db = database di "-- @database" (o "")
DbtExercise* dbt_exercises_parse(const char* script, int* n, char* db, size_t dbn, char* err, size_t errn);
void dbt_exercises_free(DbtExercise* ex, int n);
bool dbt_use(const char* db, char* err, size_t errn);   // USE db ("" = resta dov'è); false + err
// solo aggiunte in fondo: il file dell'avanzamento salva i numeri. DATA_DIFF = sbagliata ma su dati diversi da quelli
// del sigillo, quindi non si può dire (IM4)
typedef enum { DBT_CORRECT, DBT_WRONG, DBT_MISSING, DBT_ERROR, DBT_NOT_GRADED, DBT_DATA_DIFF } DbtVerdict;
const char* dbt_verdict_name(DbtVerdict v);   // "correct", "wrong", ... in inglese, da tradurre
// corregge answer (non quella dello script) dopo USE db; *mine / *expected (se non NULL) = i due risultati,
// NULL se mancano (l'atteso manca se l'esercizio è sigillato): da liberare con db_result_free
DbtVerdict dbt_check_one(DbtExercise* x, const char* db, const char* answer,
                         QueryResult** mine, QueryResult** expected, char* detail, size_t detn);
// righe dell'atteso che mancano in got e righe di got in più (come multiinsiemi), contate tutte; la griglia ha
// una prima colonna "missing"/"extra" e poi le colonne dell'atteso, al massimo limit righe per tipo.
// NULL se il numero di colonne è diverso o manca memoria; da liberare con db_result_free
QueryResult* dbt_diff(const QueryResult* want, const QueryResult* got, int limit, int* missing, int* extra);

// avanzamento della pagina Learn: un file per corso (chiave = impronta dei titoli), una riga
// "<DbtVerdict> <impronta della risposta> <titolo>" per esercizio corretto. load ripristina solo dove
// verdict[i] < 0 e la risposta è ancora la stessa; dice quanti. I numeri sono i valori di DbtVerdict: solo aggiunte in fondo
unsigned long long dbt_course_key(const DbtExercise* ex, int n);
bool dbt_progress_save(const char* path, const DbtExercise* ex, const signed char* verdict, int n);
int dbt_progress_load(const char* path, const DbtExercise* ex, signed char* verdict, int n);

// piano passo per passo: EXPLAIN ANALYZE dello statement con la colonna "What happens" (frase semplice per passo,
// in inglese da tradurre); NULL + err
QueryResult* dbt_plan_steps(const char* stmt, char* err, size_t errn);

#endif
