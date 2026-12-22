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

enum { ASSIST_CLAUDE = 0, ASSIST_OPENAI = 1 };         // API Messages di Claude o /v1/chat/completions (Ollama, LM Studio, vLLM…)

typedef struct {
    int provider;
    const char* url;                                     // base, es. http://localhost:11434/v1; NULL o "" = predefinito
    const char* model;                                   // obbligatorio per ASSIST_OPENAI
    const char* key;                                     // NULL o "" = nessuna (Claude: ANTHROPIC_API_KEY o il login di ant)
} AssistConfig;

// corpo JSON della richiesta (model, max_tokens, system con lo schema, messages); malloc'd, NULL se manca memoria.
// stmt può essere NULL o vuoto
char* assistant_request_json(int provider, const char* model, const char* db, const char* schema, const char* stmt, const char* question);

// testo per l'editor dalla risposta JSON dell'API (blocchi "text"; fuori dai ```sql le righe diventano commenti);
// malloc'd. NULL + messaggio in err se la risposta è un errore, un rifiuto o non contiene testo
char* assistant_parse_reply(const char* json, size_t len, char* err, size_t errn);

// c NULL = Claude configurato dall'ambiente. Domanda all'API (ANTHROPIC_API_KEY, altrimenti il login di `ant auth login`; ANTHROPIC_BASE_URL e
// SEGVAULT_ASSIST_MODEL cambiano indirizzo e modello). Bloccante, fino a 5 minuti: va chiamata fuori dal
// thread dell'interfaccia. Testo malloc'd per l'editor, NULL + messaggio in err
char* assistant_ask(const AssistConfig* c, const char* db, const char* schema, const char* stmt, const char* question, char* err, size_t errn);

// AS2, chat a più turni: turns alterna domanda e risposta (turns[0] domanda, l'ultimo è la domanda nuova), context
// va nel sistema (finestra, schema, Learn, server). Il corpo JSON e la risposta come testo semplice (senza <think>)
char* assistant_chat_json(int provider, const char* model, const char* context, const char* const* turns, int nturns);
char* assistant_chat(const AssistConfig* c, const char* context, const char* const* turns, int nturns, char* err, size_t errn);
// AS2: il primo blocco ```sql (o ``` senza lingua) della risposta, malloc'd; NULL se non c'è
#define ASSIST_CONTEXT_MAX (256u << 10)   // contesto mandato al modello, oltre si tronca

char* assistant_sql_block(const char* reply);

#endif
