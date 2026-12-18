/*
SCOPO: cattura delle email di sviluppo (come Mailpit / MailHog): un server SMTP locale accetta ogni
       messaggio senza consegnarlo, lo salva come .eml e lo mostra in una pagina web
       (http://localhost:PORTA/.segvault/mail) con un'API JSON per i test automatici.
       Le app lo usano come un server SMTP qualsiasi (Laravel MAIL_PORT, Symfony MAILER_DSN,
       Nodemailer, Django EMAIL_PORT); mail() di PHP ci arriva da solo (vedi mail_sendmail_main).
       Nessuna dipendenza esterna.
*/
#ifndef SV_MAIL_H
#define SV_MAIL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include "json.h"

#ifdef _WIN32
  #include <winsock2.h>
  typedef SOCKET ml_sock;
#else
  typedef int ml_sock;
#endif

typedef struct MailStore MailStore;

// apre (o crea) la cartella dei messaggi e ne legge l'elenco; NULL + err se non si può
MailStore* mail_store_open(const char* dir, char* err, size_t errsz);
void       mail_store_free(MailStore* m);
int        mail_count(MailStore* m);
long       mail_seq(MailStore* m);    // cambia a ogni messaggio salvato o cancellato (GET /.segvault/mail/api/events)
// chiamata a ogni messaggio salvato (per il registro del server), fuori dai lock dell'archivio
typedef void (*MailNotify)(void* ud, const char* client, const char* from, const char* to, const char* subject, long id);
void       mail_set_notify(MailStore* m, MailNotify fn, void* ud);
// casella del sito (P4.14) dei messaggi da mail() di PHP: dalla cartella dello script, il nome del sito in out
// (false = nessun sito). Chiamata dal thread SMTP, fuori dai lock dell'archivio
typedef bool (*MailSiteOf)(void* ud, const char* dir, char* out, size_t cap);
void       mail_set_site_of(MailStore* m, MailSiteOf fn, void* ud);
// gli ultimi messaggi (dal più recente), al massimo max: quanti scritti in out
typedef struct { long id; long long when; char site[64]; char from[256]; char subject[512]; } MailBrief;
int        mail_recent(MailStore* m, MailBrief* out, int max);
// conservazione (P4.14): oltre max_count messaggi o max_bytes byte si cancellano i più vecchi (il più recente resta
// sempre). 0 = valori predefiniti (2 000 messaggi, 512 MB). Vale subito anche per i messaggi già tenuti
void       mail_set_limits(MailStore* m, int max_count, long long max_bytes);
long long  mail_bytes(MailStore* m);  // byte dei messaggi tenuti
// inoltro (P4.14) di un messaggio catturato a un server SMTP vero, con POST /.segvault/mail/api/messages/ID/release
// ?to=a@x,b@y (senza to: i destinatari originali). url: smtp://utente:password@host:587 (STARTTLS obbligatorio),
// smtps://...:465 (TLS) o smtp+plain://host:25 (senza TLS, senza password se non su 127.0.0.1); NULL / "" = spento.
// ca_file: le sole CA con cui verificare il server (NULL = quelle del sistema). false + err se l'indirizzo non va
bool       mail_set_relay(MailStore* m, const char* url, const char* ca_file, char* err, size_t errsz);

// una connessione SMTP (dal suo thread): risponde finché il client non chiude o stop
void mail_smtp_serve(MailStore* m, ml_sock fd, const char* client, atomic_int* stop);

// pagine e API sotto /.segvault/mail (sub = quello che segue, "" o "/..."): 0 se il percorso non è
// della posta, altrimenti lo stato HTTP; *ctype e *extra_headers puntano a stringhe costanti
int mail_web(MailStore* m, const char* method, const char* sub, const char* query, JsonBuf* out,
             const char** ctype, const char** extra_headers);

// modalità "sendmail" (sendmail_path di PHP su Linux / macOS): legge il messaggio da stdin e lo
// consegna al server SMTP di SegVault su 127.0.0.1:port. argv: gli argomenti dopo la porta
// (-f mittente, -t, -i: come sendmail). Ritorna il codice d'uscita del processo
int mail_sendmail_main(int port, int argc, char** argv);

#endif
