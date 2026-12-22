#ifndef SV_SQL_EXPLAIN_H
#define SV_SQL_EXPLAIN_H

// Spiegazione in parole semplici di un errore del motore, con cosa fare (già tradotta con tr()).
// NULL se il messaggio non è tra quelli noti.
const char* sql_error_explain(const char* err);

#endif
