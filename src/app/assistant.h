/*
SCOPO: assistente SQL (AP4). Una domanda in linguaggio naturale, lo schema del database e lo statement
       sotto il cursore vanno all'API Messages di Claude; la risposta torna come testo per l'editor:
       la spiegazione in commenti "-- ", l'SQL così com'è. Non esegue niente.
       La chiamata usa il curl di sistema (niente HTTPS nell'app): la chiave sta in un file 0600
       letto da curl -K, mai nella riga di comando.
*/
#ifndef SV_ASSISTANT_H
#define SV_ASSISTANT_H

#include <stdbool.h>
#include <stddef.h>

// corpo JSON della richiesta (model, max_tokens, system con lo schema, messages); malloc'd, NULL se manca memoria.
// stmt può essere NULL o vuoto
char* assistant_request_json(const char* model, const char* db, const char* schema, const char* stmt, const char* question);

// testo per l'editor dalla risposta JSON dell'API (blocchi "text"; fuori dai ```sql le righe diventano commenti);
// malloc'd. NULL + messaggio in err se la risposta è un errore, un rifiuto o non contiene testo
char* assistant_parse_reply(const char* json, size_t len, char* err, size_t errn);

// domanda all'API (ANTHROPIC_API_KEY, altrimenti il login di `ant auth login`; ANTHROPIC_BASE_URL e
// SEGVAULT_ASSIST_MODEL cambiano indirizzo e modello). Bloccante, fino a 5 minuti: va chiamata fuori dal
// thread dell'interfaccia. Testo malloc'd per l'editor, NULL + messaggio in err
char* assistant_ask(const char* db, const char* schema, const char* stmt, const char* question, char* err, size_t errn);

#endif
