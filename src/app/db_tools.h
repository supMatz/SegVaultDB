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

// piano passo per passo: EXPLAIN ANALYZE dello statement con la colonna "What happens" (frase semplice per passo,
// in inglese da tradurre); NULL + err
QueryResult* dbt_plan_steps(const char* stmt, char* err, size_t errn);

#endif
