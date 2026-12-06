/*
SCOPO: operazioni amministrative tipizzate per chi usa il motore come libreria (la GUI): database corrente, eliminazione
       di un database, utenti e permessi. Chi chiama passa nomi e bit, non testo SQL: nessun nome scelto da un altro
       utente può diventare SQL (CR-M11; prima la GUI componeva "GRANT ... ON `db`.* TO ..." da sé).
       Utenti e permessi vanno direttamente alle funzioni di auth.c che usano anche le istruzioni SQL (stessi controlli);
       USE e DROP DATABASE passano dall'esecuzione normale (lock, WAL, trigger del catalogo) con il nome quotato qui.
*/
#include "db_int.h"
#include "auth.h"

static bool fail(char* err, size_t n, const char* msg) { if (err && n) snprintf(err, n, "%s", msg); return false; }

// "PREFISSO `nome`" eseguito da db_execute; il nome è uno solo (sv_name_ok: niente backtick né caratteri di controllo)
static bool exec_named(const char* prefix, const char* name, char* err, size_t n) {
    if (!name || !sv_name_ok(name)) return fail(err, n, "This name has a backtick or a control character");
    char sql[SV_MAX_NAME_LEN + 40];
    snprintf(sql, sizeof(sql), "%s `%s`", prefix, name);
    QueryResult* r = db_execute(sql);
    bool ok = r && r->success;
    if (!ok) fail(err, n, r ? r->error : "Out of memory");
    if (r) db_result_free(r);
    return ok;
}

bool db_use(const char* db, char* err, size_t n) { return exec_named("USE", db, err, n); }
bool db_drop_database(const char* db, char* err, size_t n) { return exec_named("DROP DATABASE", db, err, n); }

// utenti e permessi: con il motore preso come le istruzioni SQL (db_execute_impl -> auth_statement)
#define ADMIN_CALL(expr) do {                                                    \
        if (!g_db.initialized) return fail(err, n, "The database is not open"); \
        if (!err || !n) { err = scratch; n = sizeof(scratch); }                \
        err[0] = '\0';                                                          \
        DB_LOCK_SAFE();                                                         \
        stmt_gate();                                                            \
        bool ok_ = (expr);                                                      \
        db_unlock();                                                            \
        return ok_;                                                             \
    } while (0)

bool db_user_create(const char* user, const char* password, char* err, size_t n) {
    char scratch[300];
    ADMIN_CALL(auth_user_set(g_session_user, user, password, true, false, false, err, n));
}

bool db_user_set_password(const char* user, const char* password, char* err, size_t n) {
    char scratch[300];
    ADMIN_CALL(auth_user_set(g_session_user, user, password, false, false, false, err, n));
}

bool db_user_drop(const char* user, char* err, size_t n) {
    char scratch[300];
    ADMIN_CALL(auth_user_drop(g_session_user, user, false, err, n));
}

bool db_grant(const char* user, unsigned privs, const char* db, const char* table, bool admin, char* err, size_t n) {
    char scratch[300];
    ADMIN_CALL(auth_grant(g_session_user, true, privs, db ? db : "*", table ? table : "*", admin, user, err, n));
}

bool db_revoke(const char* user, unsigned privs, const char* db, const char* table, bool admin, char* err, size_t n) {
    char scratch[300];
    ADMIN_CALL(auth_grant(g_session_user, false, privs, db ? db : "*", table ? table : "*", admin, user, err, n));
}
