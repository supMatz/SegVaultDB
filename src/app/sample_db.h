/*
SCOPO: i database di esempio a un clic (università, negozio, noleggio di film): gli script di
       examples/ inclusi nell'eseguibile, così il menu li esegue senza cercare file su disco.
*/
#ifndef SV_SAMPLE_DB_H
#define SV_SAMPLE_DB_H

// lo script SQL dell'esempio i (0..2), terminato da '\0'; NULL fuori intervallo
const char* sample_db_sql(int i);

#endif
