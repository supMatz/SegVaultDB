/*
SCOPO: utenti e permessi del motore (come gli account di MySQL).
       - utenti con password (SHA-256 con sale, iterato), salvati in users.dat nella cartella dei dati
       - permessi SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER su *.* | db.* | db.tabella;
         WITH GRANT OPTION = amministratore (gestisce utenti e permessi)
       - istruzioni CREATE / ALTER / DROP USER, GRANT, REVOKE, SHOW USERS, SHOW GRANTS
       - controllo di ogni statement prima dell'esecuzione (tabelle lette e scritte, anche nelle
         subquery, nei JOIN e nelle CTE)
       Senza utente di sessione (stringa vuota) si è "root": tutto è permesso. La GUI lavora così;
       il server imposta l'utente della richiesta quando è richiesto il login.
       Usato da db_api.c con il lock del motore già preso.
*/
#ifndef SV_AUTH_H
#define SV_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUTH_SELECT 0x01u
#define AUTH_INSERT 0x02u
#define AUTH_UPDATE 0x04u
#define AUTH_DELETE 0x08u
#define AUTH_CREATE 0x10u
#define AUTH_DROP   0x20u
#define AUTH_ALTER  0x40u
#define AUTH_EXECUTE        0x80u
#define AUTH_ALTER_ROUTINE  0x100u
#define AUTH_CREATE_ROUTINE 0x200u
#define AUTH_CREATE_VIEW    0x400u
#define AUTH_SHOW_VIEW      0x800u
#define AUTH_TRIGGER        0x1000u
#define AUTH_INDEX          0x2000u
#define AUTH_REFERENCES     0x4000u
#define AUTH_EVENT          0x8000u
#define AUTH_LOCK_TABLES    0x10000u
#define AUTH_CREATE_TMP     0x20000u
#define AUTH_NPRIVS 18
#define AUTH_ALL    0x3FFFFu
// I sette permessi storici (fino a 1.10) e quello che ciascuno concede oggi: chi aveva CREATE poteva creare viste e
// procedure, chi aveva ALTER indici e trigger. Le righe vecchie del file utenti e le colonne della GUI usano questi gruppi
#define AUTH_LEGACY_ALL 0x7Fu
unsigned auth_expand_legacy(unsigned old);   // una riga vecchia del file utenti: i permessi che concedeva
unsigned auth_legacy_groups(unsigned old);   // le colonne della GUI: CREATE = CREATE, CREATE ROUTINE, CREATE VIEW, EVENT, ...
unsigned auth_legacy_view(unsigned p);       // al contrario: le colonne il cui gruppo è tutto concesso

struct ASTNode;

bool auth_init(const char* data_dir);     // legge users.dat (se c'è); false = file danneggiato (non toccato)
const char* auth_init_error(void);
void auth_shutdown(void);

// istruzione di gestione degli utenti? (tokens = TokenList del solo statement). Se sì la esegue,
// mette il risultato in *out (QueryResult* di db_api.h, malloc'd) e ritorna true
bool auth_statement(const void* tokens, const char* session_user, const char* cur_db, void** out);

// operazioni tipizzate (le usano le istruzioni SQL qui sopra e db_user_* / db_grant di db_api.h); session_user = chi
// le chiede ("" / NULL = root). false = errore in err. db / table "*" = tutti; option = WITH GRANT OPTION (grant) o
// REVOKE GRANT OPTION (revoke), solo su *.*
bool auth_user_set(const char* session_user, const char* name, const char* pw, bool create, bool if_not_exists,
                   bool native, char* err, size_t errn);
bool auth_user_drop(const char* session_user, const char* name, bool if_exists, char* err, size_t errn);
bool auth_grant(const char* session_user, bool grant, unsigned privs, const char* db, const char* table, bool option,
                const char* name, char* err, size_t errn);

// lo statement è permesso all'utente? (cur_db = database corrente, "" se nessuno)
bool auth_check(const char* user, const struct ASTNode* stmt, const char* cur_db, char* err, size_t errn);

// hash delle password: "$p2$<giri>$<hex>" (PBKDF2-HMAC-SHA256); vedi auth.c
#define AUTH_HASH_MAX    96
#define AUTH_PBKDF2_ITER 100000
bool     auth_login(const char* user, const char* password);
bool     auth_user_exists(const char* user);
bool     auth_is_admin(const char* user);
bool     auth_is_role(const char* user);      // CREATE ROLE: non entra mai, non conta come utente
// login in due tempi: sale e hash copiati (sotto il lock del motore), poi l'hash lento calcolato fuori
bool     auth_user_secret(const char* user, char salt[33], char hash[AUTH_HASH_MAX]);
bool     auth_password_matches(const char* salt, const char* hash, const char* password);
bool     auth_hash_is_current(const char* hash);   // PBKDF2 con almeno AUTH_PBKDF2_ITER giri?
// dopo una verifica riuscita (sale e hash quelli copiati): ricorda SHA256(SHA256(pw)) per caching_sha2 e
// rifà un hash vecchio; true se l'hash è stato rifatto
bool     auth_password_verified(const char* user, const char* salt, const char* hash, const char* password);
void     auth_pbkdf2_sha256(const void* pw, size_t pl, const void* salt, size_t sl, unsigned iter, uint8_t out[32]);
// caching_sha2_password: SHA256(SHA256(pw)); verifica di una risposta veloce; login (1 / 0 / -2 = serve
// l'accesso completo con la password in chiaro)
void     auth_sha2_stage2(const char* password, uint8_t out[32]);
bool     auth_sha2_check(const uint8_t stage2[32], const uint8_t nonce[20], const uint8_t* resp, size_t rlen);
int      auth_login_sha2(const char* user, const uint8_t nonce[20], const uint8_t* resp, size_t rlen);
bool     auth_has_native(const char* user);          // ha il verificatore mysql_native_password?
bool     auth_requires_ssl(const char* user);       // REQUIRE SSL: login solo su una connessione cifrata (P4.29)
// limiti di risorse (P4.29): conta uno statement / una connessione; false (e il messaggio di MySQL in err) se oltre
bool     auth_count_stmt(const char* user, bool update, char* err, size_t errn);
bool     auth_stmt_limited(const char* user);       // ha MAX_QUERIES / MAX_UPDATES_PER_HOUR?
bool     auth_conn_open(const char* user, char* err, size_t errn);
void     auth_conn_close(const char* user);
unsigned long auth_users_version(void);   // cambia a ogni CREATE / ALTER / DROP USER, GRANT, REVOKE
// nessun utente non amministratore ha uno dei permessi privs su db.table?
bool     auth_only_admins(const char* db, const char* table, unsigned privs);
// tabella degli endpoint salvati dell'API HTTP (vedi server.c)
#define AUTH_ENDPOINTS_TABLE "api_endpoints"
unsigned auth_privs(const char* user, const char* db, const char* table);   // permessi effettivi
// GRANT ... ON PROCEDURE|FUNCTION db.r: una grant con il nome della routine preceduto da questo byte (i nomi delle
// tabelle non lo hanno mai), così salvataggio, revoca e auth_privs restano quelli delle tabelle
#define AUTH_PROC_TAG '\x02'
#define AUTH_FUNC_TAG '\x03'
// priv (EXECUTE o ALTER ROUTINE) sulla routine: grant sulla routine o sul database (per EXECUTE anche su una sua tabella)
bool auth_routine_ok(const char* user, const char* db, const char* name, bool is_function, unsigned priv);
void auth_sha1(const void* data, size_t n, uint8_t out[20]);
bool auth_random_bytes(uint8_t* out, size_t n);   // byte del sistema (urandom / rand_s); false se non disponibili
// login col protocollo MySQL (mysql_native_password): 1 = giusto, 0 = sbagliato,
// -1 = utente creato prima del supporto MySQL (va reimpostata la password con ALTER USER)
int  auth_login_native(const char* user, const uint8_t scramble[20], const uint8_t* resp, size_t rlen);
bool auth_can_see_db(const char* user, const char* db);              // qualche permesso nel database?
int      auth_user_count(void);
const char* auth_user_name(int i);
// permessi dati esattamente su db.table (senza ereditare da *.* o db.*)
unsigned auth_grant_on(const char* user, const char* db, const char* table);
// P4.29: permessi dati sulle colonne di db.table (col = NULL: di una colonna qualsiasi); non include la tabella
unsigned auth_col_privs(const char* user, const char* db, const char* table, const char* col);
unsigned auth_col_any(const char* user, const char* db, const char* table);
int      auth_grant_count(const char* user);
bool     auth_grant_at(const char* user, int i, char* db, char* table, unsigned* privs);   // db/table SV_MAX_NAME_LEN byte; false sulle routine

void auth_sha256(const void* data, size_t n, uint8_t out[32]);
const char* auth_priv_name(unsigned bit);

#endif
