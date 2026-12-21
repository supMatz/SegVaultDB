// ─────────────────────────────────────────────────────────────────
// FILE: src/server/replica.c
// SCOPO: (PD1) la replica: un filo si collega al sorgente come un client MySQL, chiede il binlog
//        (COM_BINLOG_DUMP) e passa ogni evento a binlog_apply.c, che lo trasforma in SQL eseguito sul motore
//        con una sessione propria. A ogni confine di transazione il log locale va su disco e poi la posizione
//        in <data>/replica.pos: dopo una caduta si riparte da lì (al più si rifà l'ultima transazione).
// shortcut: consegna almeno una volta: dopo una caduta fra il COMMIT e il salvataggio della posizione una
//           tabella senza chiave può avere una riga doppia e un DDL rifatto può fallire; se serve, posizione
//           salvata nella stessa transazione dei dati.
// shortcut: la replica non è in sola lettura e non filtra i server_id (niente replica circolare);
//           da fare se qualcuno scrive sulla replica per sbaglio.
// ─────────────────────────────────────────────────────────────────
#include "mysql_client.h"
#include "server_int.h"
#include "replica.h"
#include "../tx/binlog_apply.h"
#include "../platform_compat.h"

#define SV_THREAD_STACK ((size_t)8 << 20)

struct Replica {
    SvServer* s;
    char host[256];
    int  port;
    char user[128];
    char pw[256];
    char pos_path[1024];
    sv_mutex mx;                // m.fd e live: replica_stop chiude la connessione da un altro thread
    Mc   m;
    bool live;
    atomic_int stop;
    DbSession* ds;
    BinlogApply* ba;
    uint32_t server_id;
    char file[256];             // posizione salvata (ultimo confine)
    unsigned long long pos;
#ifdef _WIN32
    HANDLE th;
#else
    pthread_t th;
#endif
};

// ── posizione ───────────────────────────────────────────────────

// 1 = letta, 0 = il file non c'è, -1 = illeggibile
static int pos_load(Replica* r) {
    FILE* f = fopen(r->pos_path, "r");
    if (!f) return 0;
    char a[300], b[64];
    bool ok = fgets(a, sizeof(a), f) && fgets(b, sizeof(b), f);
    fclose(f);
    if (!ok) return -1;
    a[strcspn(a, "\r\n")] = 0;
    char* e;
    unsigned long long p = strtoull(b, &e, 10);
    if (!a[0] || strlen(a) >= sizeof(r->file) || e == b || p < 4) return -1;
    sv_strlcpy(r->file, sizeof(r->file), a);
    r->pos = p;
    return 1;
}

static bool pos_save(Replica* r) {
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", r->pos_path);
    FILE* f = sv_fopen_private(tmp, "w");
    if (!f) return false;
    fprintf(f, "%s\n%llu\n", ba_file(r->ba), (unsigned long long)ba_pos(r->ba));
    if (!sv_fclose_replace(f, tmp, r->pos_path)) return false;
    sv_strlcpy(r->file, sizeof(r->file), ba_file(r->ba));
    r->pos = ba_pos(r->ba);
    return true;
}

// ── motore ──────────────────────────────────────────────────────

// attesa di un lock: lascia il turno del server come le richieste (vedi lock_wait_leave), ma senza exec_begin,
// così il watchdog delle query lente non annulla gli statement della replica
static void rep_wait_leave(void* ud) { mx_unlock(&((SvServer*)ud)->exec_mx); }
static void rep_wait_enter(void* ud) { mx_lock(&((SvServer*)ud)->exec_mx); }

// shortcut: un giro del motore per statement; raggrupparli se serve più velocità di applicazione
static bool rep_exec(void* ud, const char* sql, char* err, size_t errn) {
    Replica* r = ud;
    mx_lock(&r->s->exec_mx);
    for (;;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter_hold(r->ds)) break;
        mx_unlock(&r->s->exec_mx);
        if (atomic_load(&r->stop)) { snprintf(err, errn, "stopping"); return false; }
        db_session_wait(seq, 200);
        mx_lock(&r->s->exec_mx);
    }
    QueryResult* q = db_execute(sql);
    bool ok = q && q->success;
    if (!ok) snprintf(err, errn, "%.300s [%.300s]", q ? q->error : "out of memory", sql);
    db_result_free(q);
    db_session_leave_release(r->ds);
    mx_unlock(&r->s->exec_mx);
    return ok;
}

static int rep_cols(void* ud, const char* db, const char* tbl, BaCol* out, int max) {
    (void)ud;
    return db_table_cols(db, tbl, out, max);
}

// ── sorgente ────────────────────────────────────────────────────

static void rep_log(const char* what, const char* why) {
    fprintf(stderr, "replica: %s: %s\n", what, why);
    fflush(stderr);
}

// un collegamento al sorgente: 1 = è caduto dopo aver letto (riprovare subito), 0 = riprovare più tardi,
// -1 = errore che non passa riprovando (evento non applicabile)
static int rep_stream(Replica* r) {
    bool refused;
    Mc* m = &r->m;
    if (!mc_connect(m, r->host, r->port, 60, &refused)) { rep_log("cannot connect", m->err); return 0; }
    mx_lock(&r->mx);
    bool stop = atomic_load(&r->stop);
    if (!stop) r->live = true;
    mx_unlock(&r->mx);
    if (stop) { mc_close(m); return 0; }
    int rc = 0;
    if (!mc_login(m, r->user, r->pw)) { rep_log("login failed", m->err); goto out; }
    // CRC32 come il sorgente lo scrive (MySQL 8 rifiuta il dump senza dirlo); heartbeat ogni 15 s
    mc_query(m, "SET @master_binlog_checksum='CRC32', @source_binlog_checksum='CRC32', "
                "@master_heartbeat_period=15000000000, @source_heartbeat_period=15000000000", NULL, NULL);
    const char* f = ba_file(r->ba);
    size_t fl = strlen(f);
    uint8_t cmd[300];
    uint64_t p = ba_pos(r->ba);
    if (p > 0xffffffffu) { rep_log("cannot read on", "position past 4 GB (COM_BINLOG_DUMP has 4 bytes)"); rc = -1; goto out; }
    uint32_t p4 = (uint32_t)p;
    cmd[0] = 0x12;
    for (int i = 0; i < 4; i++) cmd[1 + i] = (uint8_t)(p4 >> (8 * i));
    cmd[5] = cmd[6] = 0;                                  // flags: aspettare i nuovi eventi
    for (int i = 0; i < 4; i++) cmd[7 + i] = (uint8_t)(r->server_id >> (8 * i));
    memcpy(cmd + 11, f, fl);
    m->seq = 0;
    if (!mc_wr(m, cmd, 11 + fl)) { rep_log("lost the source", "write failed"); goto out; }
    bool told = false;
    for (;;) {
        uint8_t* pk; size_t n;
        if (!mc_rd(m, &pk, &n)) { if (!atomic_load(&r->stop)) rep_log("lost the source", "read failed or timed out"); break; }
        if (n >= 1 && pk[0] == 0xff) { mc_set_err(m, pk, n); rep_log("the source refused", m->err); free(pk); break; }
        if (n < 9 && n >= 1 && pk[0] == 0xfe) { free(pk); rc = 1; break; }      // EOF: il sorgente ha chiuso
        if (n < 20 || pk[0] != 0x00) { rep_log("lost the source", "bad packet"); free(pk); break; }
        if (!told) { printf("replica: connected to %s:%d (%s), from %s:%llu\n", r->host, r->port, m->version, f[0] ? f : "(first file)", (unsigned long long)p); fflush(stdout); told = true; }
        rc = 1;
        char err[700] = "";
        int e = ba_event(r->ba, pk + 1, (uint32_t)(n - 1), err, sizeof(err));
        free(pk);
        if (e < 0) {
            if (atomic_load(&r->stop)) break;
            rep_log("cannot apply an event", err);
            rc = -1;
            break;
        }
        // shortcut: due fsync per transazione (log e replica.pos); salvare ogni N confini se il sorgente scrive tanto
        if (e == 1 && (!db_log_sync() || !pos_save(r))) { rep_log("cannot save the position", r->pos_path); rc = -1; break; }
    }
out:
    mx_lock(&r->mx);
    r->live = false;
    mc_close(m);
    mx_unlock(&r->mx);
    return rc;
}

// ── filo ────────────────────────────────────────────────────────

static void rep_sleep(Replica* r, int ms) {
    for (int t = 0; t < ms && !atomic_load(&r->stop); t += 100) sleep_ms(100);
}

static void rep_run(Replica* r) {
    db_set_mysql_mode(true);
    db_set_lock_wait_hooks(rep_wait_leave, rep_wait_enter, r->s);
    int backoff = 1000;
    while (!atomic_load(&r->stop)) {
        int rc = rep_stream(r);
        // una transazione a metà (collegamento caduto fra BEGIN e COMMIT) si annulla e si rilegge dall'ultimo confine
        if (ba_in_tx(r->ba)) {
            char err[700];
            rep_exec(r, "ROLLBACK", err, sizeof(err));
            ba_reset_tx(r->ba);
        }
        ba_set_pos(r->ba, r->file, r->pos);
        if (rc < 0) { fprintf(stderr, "replica stopped: fix the cause, then restart the server\n"); fflush(stderr); return; }
        if (rc == 1) backoff = 1000;
        rep_sleep(r, backoff);
        if (backoff < 60000) backoff *= 2;
    }
}

#ifdef _WIN32
static DWORD WINAPI rep_thread(LPVOID arg) { rep_run(arg); return 0; }
#else
static void* rep_thread(void* arg) { rep_run(arg); return NULL; }
#endif

static uint32_t rep_id(const char* data_dir) {
    char h[256] = "";
    gethostname(h, sizeof(h) - 1);
    uint32_t x = 2166136261u;                             // FNV-1a di host e cartella: diverso fra le repliche
    for (const char* p = h; *p; p++) x = (x ^ (uint8_t)*p) * 16777619u;
    for (const char* p = data_dir; *p; p++) x = (x ^ (uint8_t)*p) * 16777619u;
    return x < 2 ? x + 2 : x;                             // 0 non vale e 1 è SegVault stesso (bl_server_id)
}

Replica* replica_start(SvServer* s, const ReplicaConfig* c, char* err, size_t errn) {
    Replica* r = calloc(1, sizeof(Replica));
    if (!r) { snprintf(err, errn, "out of memory"); return NULL; }
    r->s = s;
    r->port = c->port;
    r->m.fd = MC_NOSOCK;
    const char* u = c->user && c->user[0] ? c->user : "root";
    const char* pw = c->password ? c->password : "";
    if (!c->host || strlen(c->host) >= sizeof(r->host) || strlen(u) >= sizeof(r->user) || strlen(pw) >= sizeof(r->pw) ||
        (size_t)snprintf(r->pos_path, sizeof(r->pos_path), "%s/replica.pos", c->data_dir) >= sizeof(r->pos_path)) {
        snprintf(err, errn, "replica host, user, password or data directory too long");
        free(r);
        return NULL;
    }
    sv_strlcpy(r->host, sizeof(r->host), c->host);
    sv_strlcpy(r->user, sizeof(r->user), u);
    sv_strlcpy(r->pw, sizeof(r->pw), pw);
    int got = pos_load(r);
    if (got < 0) { snprintf(err, errn, "%s is damaged: delete it to start again from --replica-from", r->pos_path); free(r); return NULL; }
    if (got == 0) {
        const char* f = c->from_file ? c->from_file : "";
        if (strlen(f) >= sizeof(r->file)) { snprintf(err, errn, "--replica-from file name too long"); free(r); return NULL; }
        sv_strlcpy(r->file, sizeof(r->file), f);
        r->pos = c->from_pos >= 4 ? c->from_pos : 4;
    }
    mc_net_init();
    r->server_id = rep_id(c->data_dir);
    r->ds = db_session_new();
    r->ba = ba_new(rep_exec, rep_cols, r);
    if (!r->ds || !r->ba) { snprintf(err, errn, "out of memory"); db_session_end(r->ds); ba_free(r->ba); free(r); return NULL; }
    ba_set_pos(r->ba, r->file, r->pos);
    // i trigger e le cascate del sorgente sono già nel binlog come righe: qui non si rifanno
    char e2[700];
    mx_lock(&s->exec_mx);
    bool held = db_session_enter_hold(r->ds);
    if (held) { db_set_no_triggers(true); db_session_leave_release(r->ds); }
    mx_unlock(&s->exec_mx);
    if (!held || !rep_exec(r, "SET foreign_key_checks = 0", e2, sizeof(e2))) {
        snprintf(err, errn, "cannot prepare the replica session: %s", held ? e2 : "engine busy");
        db_session_end(r->ds); ba_free(r->ba); free(r); return NULL;
    }
    mx_init(&r->mx);
    atomic_init(&r->stop, 0);
#ifdef _WIN32
    r->th = CreateThread(NULL, SV_THREAD_STACK, rep_thread, r, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    bool ok = r->th != NULL;
#else
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, SV_THREAD_STACK);
    bool ok = pthread_create(&r->th, &at, rep_thread, r) == 0;
    pthread_attr_destroy(&at);
#endif
    if (!ok) { snprintf(err, errn, "cannot start the replica thread"); mx_destroy(&r->mx); db_session_end(r->ds); ba_free(r->ba); free(r); return NULL; }
    printf("replica: reading %s:%d from %s:%llu\n", r->host, r->port, r->file[0] ? r->file : "(first file)", r->pos);
    fflush(stdout);
    return r;
}

// shortcut: fermata durante un connect: si aspetta fino a 10 s (connect_wait non si interrompe)
void replica_stop(Replica* r) {
    if (!r) return;
    mx_lock(&r->mx);
    atomic_store(&r->stop, 1);
    if (r->live) mc_abort(&r->m);
    mx_unlock(&r->mx);
#ifdef _WIN32
    WaitForSingleObject(r->th, INFINITE);
    CloseHandle(r->th);
#else
    pthread_join(r->th, NULL);
#endif
    db_session_end(r->ds);
    ba_free(r->ba);
    mx_destroy(&r->mx);
    free(r);
}
