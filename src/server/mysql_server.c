/*
SCOPO: il server del protocollo MySQL (login, comandi, prepared statement, cursori, SHOW PROCESSLIST / KILL)
       sopra db_api.h. Diviso da server.c (CR-M6); i tipi comuni stanno in server_int.h.
*/
#ifdef _WIN32
  #define _CRT_RAND_S
#endif
#include "server_int.h"
#include "../tx/binlog.h"

// ── protocollo MySQL ────────────────────────────────────────────
// Una connessione MySQL è una sessione del motore (database e transazione propri), con l'utente
// del login. Ogni comando prende il motore come una richiesta HTTP (exec_mx).


// legge un pacchetto (anche spezzato in più parti da 16 MB); false su chiusura o errore
// come fill(), anche attraverso TLS
static bool my_fill(SvServer* s, Conn* c, InBuf* in, size_t need) {
    if (!c->mytls) return fill(c->fd, in, need, &s->stop);
    while (in->len < need) {
        if (s->stop) return false;
        if (in->cap < need + 1) {
            size_t nc = in->cap ? in->cap : 8192;
            while (nc < need + 1) nc *= 2;
            char* nd = realloc(in->data, nc);
            if (!nd) return false;
            in->data = nd;
            in->cap = nc;
        }
        size_t room = in->cap - 1 - in->len;
        int r = tls_read(c->mytls, in->data + in->len, room > (1u << 30) ? (1 << 30) : (int)room);
        if (r <= 0) return false;
        in->len += (size_t)r;
    }
    in->data[in->len] = '\0';
    return true;
}

bool my_read(SvServer* s, Conn* c, InBuf* in, MyPkt* out, size_t max) {
    size_t total = 0;
    uint8_t* buf = NULL;
    for (;;) {
        if (!my_fill(s, c, in, 4)) { free(buf); return false; }
        const uint8_t* h = (const uint8_t*)in->data;
        size_t len = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16;
        out->seq = h[3];
        if (total + len > max) { free(buf); return false; }
        if (!my_fill(s, c, in, 4 + len)) { free(buf); return false; }
        uint8_t* nb = realloc(buf, total + len + 1);
        if (!nb) { free(buf); return false; }
        buf = nb;
        memcpy(buf + total, in->data + 4, len);
        total += len;
        memmove(in->data, in->data + 4 + len, in->len - 4 - len);
        in->len -= 4 + len;
        if (len < 0xffffff) break;
    }
    buf[total] = 0;
    out->p = buf;
    out->n = total;
    atomic_fetch_add(&s->my_bytes_in, (long long)total + 4);
    return true;
}

static bool my_send_bytes(Conn* c, const char* p, size_t n) {
    bool ok = c->mytls ? tls_write(c->mytls, p, n) : send_all(c->fd, p, n);
    if (ok && c->s) atomic_fetch_add(&c->s->my_bytes_out, (long long)n);
    return ok;
}

// i pacchetti riversati su file (resultset grandi, P1.14) prima di quelli in memoria
static bool my_send(Conn* c, MwOut* o) {
    bool ok = !o->oom && !o->spill_err;
    if (o->spill) {
        FILE* f = (FILE*)o->spill;
        char* buf = malloc(1 << 16);                     // (non per thread: P2.16)
        if (!buf) ok = false;
        rewind(f);
        size_t got;
        while (ok && (got = fread(buf, 1, 1 << 16, f)) > 0) ok = my_send_bytes(c, buf, got);
        if (ferror(f)) ok = false;
        free(buf);
        fclose(f);
        o->spill = NULL;
    }
    o->spill_err = false;
    ok = ok && my_send_bytes(c, (const char*)o->p, o->n);
    o->n = 0;
    return ok;
}

// righe di una SELECT a blocchi verso il client (P1.14): pacchetti nel buffer, oltre 4 MB su file temporaneo
// binary: risposta a COM_STMT_EXECUTE (righe in formato binario, tipi delle colonne dal primo blocco)
typedef struct { MwOut* o; const char* db; unsigned st; bool binary; unsigned* types; } MySink;
static bool my_sink_begin(void* ud, const QueryResult* r) {
    MySink* m = ud;
    if (m->binary) {
        free(m->types);
        m->types = mw_binary_types(r, m->db);
        if (!m->types) { m->o->oom = true; return false; }
        mw_resultset_binary_head(m->o, r, m->db, m->st);
    } else mw_resultset_head(m->o, r, m->db, m->st);
    return !m->o->oom;
}
static bool my_sink_rows(void* ud, const QueryResult* r) {
    MySink* m = ud;
    if (m->binary) mw_resultset_binary_rows(m->o, r, m->types);
    else mw_resultset_rows(m->o, r);
    return !m->o->oom && mw_spill(m->o, (size_t)4 << 20);
}


// USE `db` per un nome mandato dal client (handshake, COM_CHANGE_USER, COM_INIT_DB): intero o niente. Con
// "%.63s" un nome più lungo veniva troncato e la sessione finiva in un altro database; un backtick nel nome
// usciva dalle virgolette. Il risultato è quello di db_execute (errore "Unknown database" se il nome non va)
static QueryResult* my_use_db(const char* name) {
    char use[SV_MAX_NAME_LEN + 16];
    if (!sv_name_ok(name) || strlen(name) >= SV_MAX_NAME_LEN) {
        QueryResult* r = calloc(1, sizeof(QueryResult));   // (il nome non si ripete: può avere caratteri di controllo)
        if (r) snprintf(r->error, sizeof(r->error), "Unknown database (invalid name)");
        return r;
    }
    snprintf(use, sizeof(use), "USE `%s`", name);
    return db_execute(use);
}

static void my_error(MwOut* o, const char* msg) {
    const char* st;
    unsigned code = sv_errcode(msg, &st);
    mw_err(o, code, st, msg);
}

// login col protocollo MySQL: utenti di SegVault; "root" col token = accesso completo; server senza token né
// --users = locale e aperto: qualunque nome entra come root.
//   mysql_native_password: solo per chi ha il verificatore SHA1(SHA1(pw)) (IDENTIFIED WITH mysql_native_password)
//   caching_sha2_password (MySQL 8): accesso veloce da SHA256(SHA256(pw)) in memoria; altrimenti accesso
//   completo con la password in chiaro, ammessa solo su TLS o socket Unix, altrimenti cifrata con la chiave
//   RSA del server (il client la chiede col byte 0x02)
// 1 = dentro (user = nome, "" per root), 0 = no, -1 = no con un messaggio in msg; la risposta d'errore la manda
// chi chiama, quella di successo intermedia (0x03) questa funzione
// porta locale di un socket TCP (0 = non nota)
int sock_local_port(sock_t fd) {
    struct sockaddr_in a;
    socklen_t l = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (fd == BAD_SOCK || getsockname(fd, (struct sockaddr*)&a, &l) != 0 || a.sin_family != AF_INET) return 0;
    return ntohs(a.sin_port);
}
static int my_local_port(const Conn* c) { return sock_local_port(c->fd); }

static bool open_mode(SvServer* s) { return !s->token && !s->root_pw && !s->cfg.require_login; }

// P4.21: il client è lo stesso utente del sistema operativo del server? 1 sì, 0 no, -1 non si sa (Windows, TCP fuori
// da Linux, connessione non trovata). Socket Unix: SO_PEERCRED / getpeereid. TCP locale su Linux: la riga della
// connessione in /proc/net/tcp (indirizzo e porta del client = suo lato locale) dà l'utente proprietario.
// SEGVAULT_TEST_OWNER_UID (solo per i test) finge un altro proprietario del server
#ifndef _WIN32
static long owner_uid(void) {
    const char* t = getenv("SEGVAULT_TEST_OWNER_UID");
    return t && *t ? atol(t) : (long)geteuid();
}
#endif
int peer_same_user(sock_t fd, bool unix_sock, const char* ip, int port, int local_port) {
#ifdef _WIN32
    (void)fd; (void)unix_sock; (void)ip; (void)port; (void)local_port;
    return -1;
#else
    if (unix_sock) {
#ifdef __linux__
        struct ucred cr;
        socklen_t l = sizeof(cr);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) != 0) return -1;
        return (long)cr.uid == owner_uid();
#else
        uid_t u; gid_t g;
        if (getpeereid(fd, &u, &g) != 0) return -1;
        return (long)u == owner_uid();
#endif
    }
#ifdef __linux__
    struct in_addr a;
    if (!ip || inet_pton(AF_INET, ip, &a) != 1 || (ntohl(a.s_addr) >> 24) != 127 || port <= 0 || local_port <= 0) return -1;
    FILE* f = fopen("/proc/net/tcp", "r");
    if (!f) return -1;
    char want[32], line[512];
    snprintf(want, sizeof(want), "%08X:%04X", (unsigned)a.s_addr, (unsigned)port);   // ordine dei byte della macchina
    int r = -1;
    while (fgets(line, sizeof(line), f)) {
        char loc[64], rem[64];
        unsigned st;
        long uid;
        if (sscanf(line, " %*d: %63s %63s %x %*s %*s %*s %ld", loc, rem, &st, &uid) != 4) continue;
        const char* rp = strchr(rem, ':');
        if (strcasecmp(loc, want) || !rp || strtol(rp + 1, NULL, 16) != local_port) continue;
        r = uid == owner_uid();
        break;
    }
    fclose(f);
    return r;
#else
    (void)ip; (void)port; (void)local_port;
    return -1;
#endif
#endif
}

static bool token_native_ok(const char* token, const uint8_t scramble[20], const uint8_t* resp, size_t rlen) {
    uint8_t a[20], b[20];
    auth_sha1(token, strlen(token), a);
    auth_sha1(a, 20, b);
    uint8_t buf[40], x[20], cand[20], chk[20];
    memcpy(buf, scramble, 20);
    memcpy(buf + 20, b, 20);
    auth_sha1(buf, 40, x);
    if (rlen != 20) return false;
    for (int i = 0; i < 20; i++) cand[i] = resp[i] ^ x[i];
    auth_sha1(cand, 20, chk);
    return !memcmp(chk, b, 20);
}

static bool const_eq(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned d = (unsigned)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

// accesso completo di caching_sha2_password: legge la password (in chiaro su canale sicuro, o cifrata RSA)
static int my_sha2_full(SvServer* s, Conn* c, InBuf* in, MwOut* o, const char* uname, bool root_tok,
                        const uint8_t scramble[20], char* msg, size_t msz) {
    static const uint8_t full = 0x04;
    mw_auth_more(o, &full, 1);
    MyPkt pk;
    if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
    o->seq = (uint8_t)(pk.seq + 1);
    char pw[600];
    pw[0] = '\0';
    bool secure = c->mytls || c->unix_sock;
    if (pk.n == 1 && pk.p[0] == 0x02 && !secure) {             // il client chiede la chiave pubblica
        free(pk.p);
        const char* pem = tls_rsa_public_pem();
        if (!pem) {
            snprintf(msg, msz, "Authentication requires a secure connection: connect with TLS (--https) or over the "
                               "Unix socket, or install OpenSSL 3 so SegVault can offer an RSA key");
            return -1;
        }
        mw_auth_more(o, pem, strlen(pem));
        if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
        o->seq = (uint8_t)(pk.seq + 1);
        uint8_t plain[600];
        int n = tls_rsa_decrypt(pk.p, pk.n, plain, sizeof(plain) - 1);
        free(pk.p);
        if (n <= 0) return 0;
        for (int i = 0; i < n; i++) plain[i] ^= scramble[i % 20];      // password + '\0', XOR col nonce
        size_t l = strnlen((const char*)plain, (size_t)n);
        if (l >= sizeof(pw)) return 0;
        memcpy(pw, plain, l);
        pw[l] = '\0';
        memset(plain, 0, sizeof(plain));
    } else if (secure) {                                          // password in chiaro + '\0'
        size_t l = strnlen((const char*)pk.p, pk.n);
        if (l >= sizeof(pw)) { free(pk.p); return 0; }
        memcpy(pw, pk.p, l);
        pw[l] = '\0';
        memset(pk.p, 0, pk.n);
        free(pk.p);
    } else {                                                      // password in chiaro su TCP: rifiutata
        free(pk.p);
        snprintf(msg, msz, "Authentication requires a secure connection");
        return -1;
    }
    int r = root_tok ? (const_eq(pw, s->token ? s->token : s->root_pw) ? 1 : 0) : (db_login(uname, pw) ? 1 : 0);
    memset(pw, 0, sizeof(pw));
    return r;
}

int my_login(SvServer* s, Conn* c, InBuf* in, MwOut* o, const MwLogin* lg, const uint8_t scramble[20],
                    char* user, size_t un, char* msg, size_t msz) {
    user[0] = msg[0] = '\0';
    uint8_t resp[64];
    size_t rlen = lg->auth_len < sizeof(resp) ? lg->auth_len : sizeof(resp);
    memcpy(resp, lg->auth, rlen);
    const char* plugin = lg->plugin[0] ? lg->plugin : "mysql_native_password";
    const char* secret = s->token ? s->token : s->root_pw;     // token, o password di root (P4.21)
    bool root_tok = secret && !strcmp(lg->user, "root");
    // P4.21: con la password di root lo stesso utente del sistema entra senza, come nella modalità aperta
    bool owner = s->root_pw && !s->cfg.require_login &&
                 peer_same_user(c->fd, c->unix_sock, c->client, c->client_port, c->unix_sock ? 0 : my_local_port(c)) == 1;
    bool open = (open_mode(s) || owner) && (!root_tok || owner);
    bool sha2 = !strcmp(plugin, "caching_sha2_password");
    bool native = !strcmp(plugin, "mysql_native_password");
    // verificatore da usare: native se il client lo usa e l'utente ce l'ha (o è root col token), altrimenti sha2
    bool use_native = open ? !sha2 : root_tok ? !sha2 : (native && db_user_has_native(lg->user));
    if ((use_native && !native) || (!use_native && !sha2)) {     // il client passa all'altro metodo
        mw_auth_switch_to(o, use_native ? "mysql_native_password" : "caching_sha2_password", scramble);
        MyPkt pk;
        if (!my_send(c, o) || !my_read(s, c, in, &pk, 4096)) return 0;
        o->seq = (uint8_t)(pk.seq + 1);
        rlen = pk.n < sizeof(resp) ? pk.n : sizeof(resp);
        memcpy(resp, pk.p, rlen);
        free(pk.p);
    }
    int r;
    bool full = false;
    if (open) r = 1;
    else if (use_native) r = root_tok ? (token_native_ok(secret, scramble, resp, rlen) ? 1 : 0)
                                      : (db_login_native(lg->user, scramble, resp, rlen) == 1 ? 1 : 0);
    else if (rlen == 0) r = 0;                                    // password vuota: nessun utente ce l'ha
    else {
        if (root_tok) {
            uint8_t st2[32];
            auth_sha2_stage2(secret, st2);
            r = auth_sha2_check(st2, scramble, resp, rlen) ? 1 : 0;
        } else r = db_login_sha2(lg->user, scramble, resp, rlen);
        if (r == -2) {
            full = true;
            r = my_sha2_full(s, c, in, o, lg->user, root_tok, scramble, msg, msz);
        }
    }
    // caching_sha2, accesso veloce riuscito: 0x03 prima dell'OK (dopo l'accesso completo arriva solo l'OK)
    if (r == 1 && !use_native && !full) {
        static const uint8_t fast_ok = 0x03;
        mw_auth_more(o, &fast_ok, 1);
    }
    // REQUIRE SSL (P4.29): il socket Unix non basta, come in MySQL; lo stesso "access denied" di una password sbagliata
    if (r == 1 && !open && !root_tok && !c->mytls && db_user_requires_ssl(lg->user)) r = 0;
    if (r == 1 && !open && !root_tok) snprintf(user, un, "%s", lg->user);
    return r;
}

static bool my_enter(SvServer* s, DbSession* ds) {
    exec_begin(s);
    for (double w0 = now_ms();;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter_hold(ds)) return true;     // il motore resta preso fino a my_leave
        exec_end(s);
        if (now_ms() - w0 >= SESSION_WAIT_MS || s->stop) return false;
        db_session_wait(seq, 200);
        exec_begin(s);
    }
}

static void my_leave(SvServer* s, DbSession* ds) {
    db_session_leave_release(ds);
    exec_end(s);
}

static unsigned my_status(bool autocommit) {
    return (in_transaction() ? MW_STATUS_IN_TRANS : 0) | (autocommit ? MW_STATUS_AUTOCOMMIT : 0);
}


// (il database è quello della sessione della connessione: db_current_database() prendeva il motore in
// esclusiva, così ogni comando aspettava le letture in corso delle altre connessioni, e dava la sessione attiva)
static void proc_begin(SvServer* s, Conn* c, DbSession* ds, const char* sql) {
    if (!s->procs) return;
    MyProc* p = &s->procs[c->slot];
    char cd[SV_MAX_NAME_LEN];
    db_session_db(ds, cd, sizeof(cd));
    char info[sizeof(p->info)];
    one_line(info, sizeof(info), sql ? sql : "");         // fuori dal lock: conn_mx è di tutte le connessioni
    mx_lock(&s->conn_mx);
    p->busy = true;
    p->since = now_ms();
    memcpy(p->info, info, sizeof(info));
    snprintf(p->db, sizeof(p->db), "%s", cd);
    atomic_store(&p->cancel, 0);
    mx_unlock(&s->conn_mx);
}

static void proc_end(SvServer* s, Conn* c) {
    if (!s->procs) return;
    mx_lock(&s->conn_mx);
    s->procs[c->slot].busy = false;
    s->procs[c->slot].info[0] = '\0';
    s->procs[c->slot].since = now_ms();
    mx_unlock(&s->conn_mx);
}

// KILL [QUERY | CONNECTION] id: amministratori (o root) su tutte, gli altri solo sulle proprie
static void my_kill(SvServer* s, Conn* c, MwOut* o, const char* user, uint32_t id, bool query_only) {
    bool admin = !user || !user[0] || auth_is_admin(user);
    int found = -1;
    bool allowed = false;
    mx_lock(&s->conn_mx);
    for (int i = 0; s->procs && i < s->nslots; i++)
        if (s->procs[i].used && s->procs[i].id == id) {
            found = i;
            allowed = admin || !strcmp(s->procs[i].user, user ? user : "");
            if (allowed) {
                atomic_store(&s->procs[i].cancel, 1);
                if (!query_only) { s->procs[i].kill_conn = true; if (s->conns[i] != BAD_SOCK) shutdown(s->conns[i], 2); }
            }
        }
    mx_unlock(&s->conn_mx);
    (void)c;
    if (found < 0) { char m[80]; snprintf(m, sizeof(m), "Unknown thread id: %u", id); mw_err(o, 1094, "HY000", m); }
    else if (!allowed) { char m[120]; snprintf(m, sizeof(m), "You are not owner of thread %u", id); mw_err(o, 1095, "HY000", m); }
    else mw_ok(o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
}

static void my_processlist(SvServer* s, MwOut* o, const char* user) {
    bool admin = !user || !user[0] || auth_is_admin(user);
    static const char* const N[] = { "Id", "User", "Host", "db", "Command", "Time", "State", "Info" };
    QueryResult r;
    memset(&r, 0, sizeof(r));
    r.success = true;
    r.num_cols = 8;
    r.col_names = (char**)N;
    // una riga per connessione (P3.11: 256 al massimo e ~430 KB sullo stack; max_clients può essere di più)
    int cap = s->nslots > 0 ? s->nslots : 1;
    Row* rows = calloc((size_t)cap, sizeof(Row));
    char (*buf)[8][210] = malloc(sizeof(*buf) * (size_t)cap);
    if (!rows || !buf) { free(rows); free(buf); mw_err(o, 1037, "HY001", "Out of memory"); return; }
    const char* vals[8];
    int n = 0;
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; s->procs && i < s->nslots && n < cap; i++) {
        MyProc* p = &s->procs[i];
        if (!p->used || (!admin && strcmp(p->user, user))) continue;
        snprintf(buf[n][0], 210, "%u", p->id);
        snprintf(buf[n][1], 210, "%s", p->user[0] ? p->user : "root");
        snprintf(buf[n][2], 210, "%s", p->host);
        snprintf(buf[n][3], 210, "%s", p->db);
        snprintf(buf[n][4], 210, "%s", p->busy ? "Query" : "Sleep");
        snprintf(buf[n][5], 210, "%.0f", (now - p->since) / 1000.0);
        snprintf(buf[n][6], 210, "%s", p->busy ? (atomic_load(&p->cancel) ? "killed" : "executing") : "");
        snprintf(buf[n][7], 210, "%s", p->busy ? p->info : "");
        n++;
    }
    mx_unlock(&s->conn_mx);
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 8; k++) vals[k] = buf[i][k];
        memset(&rows[i], 0, sizeof(rows[i]));
        db_row_set(&rows[i], 8, vals, NULL);
    }
    r.rows = rows;
    r.num_rows = n;
    mw_resultset(o, &r, "", MW_STATUS_AUTOCOMMIT);
    for (int i = 0; i < n; i++) free(rows[i].cells);
    free(rows);
    free(buf);
}

// "KILL ...", "SHOW [FULL] PROCESSLIST": true se gestita (risposta in o)
static bool my_admin_cmd(SvServer* s, Conn* c, MwOut* o, const char* sql, const char* user) {
    const char* p = sql;
    while (isspace((unsigned char)*p)) p++;
    if (!strncasecmp(p, "KILL", 4) && isspace((unsigned char)p[4])) {
        p += 4;
        while (isspace((unsigned char)*p)) p++;
        bool q = false;
        if (!strncasecmp(p, "QUERY", 5) && isspace((unsigned char)p[5])) { q = true; p += 5; }
        else if (!strncasecmp(p, "CONNECTION", 10) && isspace((unsigned char)p[10])) p += 10;
        while (isspace((unsigned char)*p)) p++;
        char* end;
        unsigned long id = strtoul(p, &end, 10);
        while (*end == ' ' || *end == ';') end++;
        if (end == p || *end) { mw_err(o, 1064, "42000", "Expected KILL [QUERY | CONNECTION] id"); return true; }
        my_kill(s, c, o, user, (uint32_t)id, q);
        return true;
    }
    if (!strncasecmp(p, "SHOW", 4) && isspace((unsigned char)p[4])) {
        p += 4;
        while (isspace((unsigned char)*p)) p++;
        if (!strncasecmp(p, "FULL", 4) && isspace((unsigned char)p[4])) { p += 4; while (isspace((unsigned char)*p)) p++; }
        if (!strncasecmp(p, "PROCESSLIST", 11)) {
            const char* e = p + 11;
            while (*e == ' ' || *e == ';') e++;
            if (!*e) { my_processlist(s, o, user); return true; }
        }
    }
    return false;
}

// ── P4.6: LOAD DATA LOCAL INFILE sul protocollo MySQL ───────────
// Il motore sa leggere un file del server; per LOCAL, come in MySQL, il file lo manda il client:
// il server risponde 0xFB + nome, il client manda il contenuto in pacchetti e poi uno vuoto.
// Il contenuto finisce in un file temporaneo e lo statement (con il percorso sostituito) va al motore.

typedef struct { size_t lit_off, lit_end, name_off, name_len; } LiSql;

static const char* li_skip(const char* p) {
    for (;;) {
        while (isspace((unsigned char)*p)) p++;
        if (p[0] == '/' && p[1] == '*') { const char* e = strstr(p + 2, "*/"); if (!e) return p + strlen(p); p = e + 2; continue; }
        if (p[0] == '-' && p[1] == '-' && (p[2] == '\0' || isspace((unsigned char)p[2]))) {
            const char* e = strchr(p + 2, '\n');
            if (!e) return p + strlen(p);
            p = e + 1;
            continue;
        }
        if (p[0] == '#') { const char* e = strchr(p + 1, '\n'); if (!e) return p + strlen(p); p = e + 1; continue; }
        return p;
    }
}

static bool li_kw(const char** pp, const char* w) {
    const char* p = li_skip(*pp);
    size_t n = strlen(w);
    if (strncasecmp(p, w, n)) return false;
    char c = p[n];
    if (c && (isalnum((unsigned char)c) || c == '_' || c == '$')) return false;
    *pp = p + n;
    return true;
}

// LOAD DATA [LOW_PRIORITY | CONCURRENT | HIGH_PRIORITY] LOCAL INFILE '<file>' ...
static bool li_parse(const char* sql, LiSql* s) {
    const char* p = sql;
    if (!li_kw(&p, "LOAD") || !li_kw(&p, "DATA")) return false;
    for (;;) {
        const char* q = p;
        if (li_kw(&q, "LOW_PRIORITY") || li_kw(&q, "CONCURRENT") || li_kw(&q, "HIGH_PRIORITY")) { p = q; continue; }
        break;
    }
    if (!li_kw(&p, "LOCAL") || !li_kw(&p, "INFILE")) return false;
    p = li_skip(p);
    if (*p != '\'' && *p != '"') return false;
    char quote = *p;
    s->lit_off = (size_t)(p - sql);
    const char* b = p + 1;
    const char* e = b;
    while (*e) {
        if (*e == '\\' && e[1]) { e += 2; continue; }
        if (*e == quote) {
            if (e[1] == quote) { e += 2; continue; }        // '' o "" dentro la stringa
            break;
        }
        e++;
    }
    if (*e != quote) return false;
    s->lit_end = (size_t)(e - sql) + 1;
    s->name_off = (size_t)(b - sql);
    s->name_len = (size_t)(e - b);
    return true;
}

// conta "LOCAL INFILE" fuori da stringhe e commenti: un solo LOAD DATA LOCAL per comando (il file è uno)
static int li_count_local(const char* sql) {
    int n = 0;
    const char* p = sql;
    while (*p) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            char q = *p++;
            while (*p) {
                if (*p == '\\' && q != '`' && p[1]) { p += 2; continue; }
                if (*p == q) { if (p[1] == q) { p += 2; continue; } p++; break; }
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') { const char* e = strstr(p + 2, "*/"); p = e ? e + 2 : p + strlen(p); continue; }
        if (p[0] == '-' && p[1] == '-' && (p[2] == '\0' || isspace((unsigned char)p[2]))) {
            const char* e = strchr(p + 2, '\n'); p = e ? e + 1 : p + strlen(p); continue;
        }
        if (p[0] == '#') { const char* e = strchr(p + 1, '\n'); p = e ? e + 1 : p + strlen(p); continue; }
        if (!strncasecmp(p, "LOCAL", 5) && !isalnum((unsigned char)p[5]) && p[5] != '_') {
            const char* q = li_skip(p + 5);
            if (!strncasecmp(q, "INFILE", 6) && !isalnum((unsigned char)q[6]) && q[6] != '_') { n++; p = q + 6; continue; }
        }
        p++;
    }
    return n;
}

// nome del file come lo intende MySQL (sequenze di escape e virgolette raddoppiate sciolte)
static char* li_unquote(const char* s, size_t n, char quote) {
    char* d = malloc(n + 1);
    if (!d) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < n) {
            char x = s[++i];
            switch (x) {
                case '0': d[o++] = '\0'; break;
                case 'b': d[o++] = '\b'; break;
                case 'n': d[o++] = '\n'; break;
                case 'r': d[o++] = '\r'; break;
                case 't': d[o++] = '\t'; break;
                case 'Z': d[o++] = '\x1a'; break;
                default:  d[o++] = x; break;
            }
        } else if (c == quote && i + 1 < n && s[i + 1] == quote) {
            d[o++] = quote;
            i++;
        } else d[o++] = c;
    }
    d[o] = '\0';
    return d;
}

static char* li_temp_path(void) {
#ifdef _WIN32
    char dir[MAX_PATH], name[MAX_PATH];
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "svl", 0, name)) return NULL;
    return sv_strdup(name);
#else
    const char* dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    size_t n = strlen(dir) + 16;
    char* p = malloc(n);
    if (!p) return NULL;
    snprintf(p, n, "%s/svldXXXXXX", dir);
    int fd = mkstemp(p);                                  // 0600
    if (fd < 0) { free(p); return NULL; }
    close(fd);
    return p;
#endif
}

// 0 = non è un LOAD DATA LOCAL; 1 = pronto (*out_sql, *out_tmp da liberare); -1 = errore già in o
static int my_local_infile(SvServer* s, Conn* c, InBuf* in, MwOut* o, const char* sql, uint32_t caps,
                           char** out_sql, char** out_tmp) {
    LiSql li;
    *out_sql = NULL;
    *out_tmp = NULL;
    int nlocal = li_count_local(sql);
    if (!nlocal) return 0;
    if (nlocal > 1) {
        mw_err(o, 1064, "42000", "Only one LOAD DATA LOCAL INFILE per command is supported");
        return -1;
    }
    if (!li_parse(sql, &li)) {                            // non è il primo statement del comando
        mw_err(o, 1064, "42000", "LOAD DATA LOCAL INFILE must be the first statement of a multi-statement command");
        return -1;
    }
    if (!(caps & MW_CLIENT_LOCAL_FILES)) {
        mw_err(o, 1148, "42000", "The used command is not allowed with this MySQL version");
        return -1;
    }
    char* name = li_unquote(sql + li.name_off, li.name_len, sql[li.lit_off]);
    if (!name) { my_error(o, "Out of memory"); return -1; }
    mw_begin(o);                                          // 0xFB + nome del file (come MySQL)
    mw_u8(o, 0xfb);
    mw_bytes(o, name, strlen(name));
    mw_end(o);
    bool sent = my_send(c, o);
    free(name);
    if (!sent) return -1;

    char* tmp = li_temp_path();
    if (!tmp) { my_error(o, "Can't create a temporary file for LOAD DATA LOCAL INFILE"); return -1; }
    FILE* f = fopen(tmp, "wb");
    if (!f) {
        char m[512];
        snprintf(m, sizeof(m), "Can't create/write to file '%.300s' (Errcode: %d \"%.60s\")", tmp, errno, strerror(errno));
        remove(tmp);
        free(tmp);
        my_error(o, m);
        return -1;
    }
    size_t max = s->cfg.max_body ? s->cfg.max_body : (16u << 20);
    uint8_t lastseq = (uint8_t)(o->seq - 1);
    bool failed = false;
    for (;;) {
        MyPkt pk;
        if (!my_read(s, c, in, &pk, max)) {
            char m[400];
            snprintf(m, sizeof(m), "Connection lost while reading the file for LOAD DATA LOCAL INFILE");
            fclose(f);
            remove(tmp);
            free(tmp);
            mw_err(o, 2013, "HY000", m);
            return -1;
        }
        lastseq = pk.seq;
        if (pk.n == 0) { free(pk.p); break; }
        if (pk.p[0] == 0xff && pk.n >= 3) {                // il client non è riuscito a leggere il file
            unsigned code = (unsigned)pk.p[1] | (unsigned)pk.p[2] << 8;
            const char* msg = pk.n > 9 && pk.p[3] == '#' ? (char*)pk.p + 9 : (char*)pk.p + 3;
            o->seq = (uint8_t)(lastseq + 1);
            mw_err(o, code, "HY000", msg);
            free(pk.p);
            fclose(f);
            remove(tmp);
            free(tmp);
            return -1;
        }
        if (fwrite(pk.p, 1, pk.n, f) != pk.n) {
            char m[512];
            snprintf(m, sizeof(m), "Can't write to file '%.300s' (Errcode: %d \"%.60s\")", tmp, errno, strerror(errno));
            free(pk.p);
            fclose(f);
            remove(tmp);
            free(tmp);
            o->seq = (uint8_t)(lastseq + 1);
            my_error(o, m);
            return -1;
        }
        free(pk.p);
    }
    if (fclose(f) != 0) failed = true;
    if (failed) {
        char m[512];
        snprintf(m, sizeof(m), "Can't write to file '%.300s' (Errcode: %d \"%.60s\")", tmp, errno, strerror(errno));
        remove(tmp);
        free(tmp);
        o->seq = (uint8_t)(lastseq + 1);
        my_error(o, m);
        return -1;
    }
    size_t tlen = strlen(tmp), slen = strlen(sql), nlen = slen - (li.lit_end - li.lit_off) + tlen + 2;
    char* ns = malloc(nlen + 1);
    if (!ns) {
        remove(tmp);
        free(tmp);
        my_error(o, "Out of memory");
        return -1;
    }
    char* w = ns;
    memcpy(w, sql, li.lit_off); w += li.lit_off;
    *w++ = '\'';
    memcpy(w, tmp, tlen); w += tlen;
    *w++ = '\'';
    memcpy(w, sql + li.lit_end, slen - li.lit_end + 1);
    o->seq = (uint8_t)(lastseq + 1);                       // la risposta continua dopo i pacchetti del client
    *out_sql = ns;
    *out_tmp = tmp;
    return 1;
}

// COM_QUERY: le istruzioni una dopo l'altra; ogni risultato è un resultset o un OK
// (binary: risposta a COM_STMT_EXECUTE, righe in formato binario).
// *autocommit è quello della connessione: con SET autocommit = 0 la prima istruzione che
// modifica i dati apre una transazione, che resta aperta fino a COMMIT / ROLLBACK (come MySQL;
// le sole letture non la aprono, così una connessione che legge non blocca chi scrive)
// prep / lits: un prepared statement già analizzato e i valori dei suoi '?' (NULL = si esegue il testo)
static void my_query_ex(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit,
                        QueryResult** cursor, DbPrepared* prep, char* const* lits, int nlits);
static void my_query(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit) {
    my_query_ex(s, c, o, sql, user, binary, autocommit, NULL, NULL, NULL, 0);
}

// cursor != NULL (EXECUTE con cursore): un resultset non si manda, resta in *cursor per COM_STMT_FETCH
static void my_query_ex(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, bool binary, bool* autocommit,
                        QueryResult** cursor, DbPrepared* prep, char* const* lits, int nlits) {
    int len = (int)strlen(sql), cap = 32, nst;
    SqlRange* ranges = NULL;
    for (;;) {
        free(ranges);
        ranges = malloc(sizeof(SqlRange) * (size_t)cap);
        if (!ranges) { mw_err(o, 1105, "HY000", "out of memory"); return; }
        nst = sql_split(sql, len, ranges, cap);
        if (nst < cap) break;
        cap *= 2;
    }
    int last = -1;
    for (int k = 0; k < nst; k++) if (ranges[k].has_code) last = k;
    if (last < 0) { mw_ok(o, 0, 0, my_status(*autocommit), NULL); free(ranges); return; }
    Response rs = {0};
    snprintf(rs.client, sizeof(rs.client), "%s", c->client);
    for (int k = 0; k <= last; k++) {
        if (!ranges[k].has_code) continue;
        int a = ranges[k].code_start, e = ranges[k].end;
        char saved = sql[e];
        sql[e] = '\0';
        unsigned more = k < last ? MW_STATUS_MORE_RESULTS : 0;
        const char* one = sql + a;
        int ac = mw_set_autocommit(one);
        if (ac >= 0) {                                     // SET autocommit = 1 conferma la transazione aperta
            sql[e] = saved;
            if (ac == 1 && in_transaction() && !db_commit()) { my_error(o, "Failed to commit"); break; }
            *autocommit = ac == 1;
            mw_ok(o, 0, 0, my_status(*autocommit) | more, NULL);
            continue;
        }
        int kind = mw_stmt_kind(one);
        if ((kind == MW_KIND_COMMIT || kind == MW_KIND_ROLLBACK) && !in_transaction()) {
            sql[e] = saved;                                // niente da confermare: in MySQL non è un errore
            mw_ok(o, 0, 0, my_status(*autocommit) | more, NULL);
            continue;
        }
        char pat[128];
        if (mw_is_show_status(one, pat, sizeof(pat))) {        // SHOW STATUS (DBeaver, Adminer, phpMyAdmin, ...)
            SvStats stt;
            sv_server_stats(s, &stt);
            char up[24], th[16], qs[24];
            snprintf(up, sizeof(up), "%.0f", stt.uptime_s);
            snprintf(th, sizeof(th), "%d", stt.connections);
            snprintf(qs, sizeof(qs), "%lld", stt.requests);
            char slowq[24];
            snprintf(slowq, sizeof(slowq), "%lld", stt.slow_queries);
            // gli stessi numeri di /api/v1/metrics, coi nomi di MySQL / MariaDB (P2.12)
            DbEngineStats es;
            if (!db_engine_stats(&es)) memset(&es, 0, sizeof(es));
            char ev[15][24];
            mx_lock(&s->conn_mx);
            snprintf(ev[11], 24, "%u", s->mysql_ids);
            mx_unlock(&s->conn_mx);
            snprintf(ev[12], 24, "%lld", atomic_load(&s->my_bytes_in));
            snprintf(ev[13], 24, "%lld", atomic_load(&s->my_bytes_out));
            snprintf(ev[14], 24, "%lld", atomic_load(&s->my_aborted));
            snprintf(ev[0], 24, "%llu", es.pool_requests);
            snprintf(ev[1], 24, "%llu", es.pool_misses);
            snprintf(ev[2], 24, "%d", es.pool_frames);
            snprintf(ev[3], 24, "%d", es.pool_used);
            snprintf(ev[4], 24, "%llu", es.pages_written);
            snprintf(ev[5], 24, "%lld", es.wal_bytes);
            snprintf(ev[6], 24, "%llu", es.lock_waits);
            snprintf(ev[7], 24, "%llu", es.deadlocks);
            snprintf(ev[8], 24, "%d", es.open_transactions);
            snprintf(ev[9], 24, "%d", es.tables);
            snprintf(ev[10], 24, "%llu", es.checkpoints);
            const char* nm[] = { "Uptime", "Threads_connected", "Threads_running", "Questions", "Queries", "Ssl_cipher", "Ssl_version",
                                 "Max_used_connections", "Open_tables", "Com_select",
                                 "Innodb_buffer_pool_read_requests", "Innodb_buffer_pool_reads", "Innodb_buffer_pool_pages_total",
                                 "Innodb_buffer_pool_pages_data", "Innodb_buffer_pool_pages_flushed", "Innodb_os_log_written",
                                 "Innodb_row_lock_waits", "Innodb_deadlocks", "Open_transactions", "Opened_tables", "Innodb_checkpoints",
                                 // la pagina di stato di phpMyAdmin le legge tutte (prima: errore interno). Key_*: la key cache
                                 // di MyISAM, che qui non c'è; Slow_queries: oltre --long-query-time (PD4)
                                 "Connections", "Bytes_received", "Bytes_sent", "Aborted_connects", "Aborted_clients",
                                 "Threads_created", "Slow_queries", "Com_admin_commands", "Key_blocks_unused", "Key_blocks_used",
                                 "Key_read_requests", "Key_reads", "Key_write_requests", "Key_writes" };
            const char* vv[] = { up, th, "1", qs, qs, c->mytls ? tls_cipher(c->mytls) : "", c->mytls ? tls_version(c->mytls) : "",
                                 th, ev[9], "0", ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7], ev[8], ev[9], ev[10],
                                 ev[11], ev[12], ev[13], ev[14], "0", ev[11], slowq, "0", "0", "0", "0", "0", "0", "0" };
            mw_name_values(o, nm, vv, (int)(sizeof(nm) / sizeof(nm[0])), pat, my_status(*autocommit) | more);
            sql[e] = saved;
            continue;
        }
        if (mw_client_noise(o, one, my_status(*autocommit) | more)) { sql[e] = saved; continue; }
        if (kind == MW_KIND_DML && !*autocommit && !in_transaction() && !db_begin()) {
            sql[e] = saved;
            my_error(o, "Failed to begin transaction");
            break;
        }
        double q0 = now_ms();
        char sink_db[128];
        const char* cdb0 = db_current_database();
        snprintf(sink_db, sizeof(sink_db), "%s", cdb0 ? cdb0 : "");
        MySink msink = { o, sink_db, my_status(*autocommit) | more, binary, NULL };
        DbRowSink dsink = { &msink, my_sink_begin, my_sink_rows };
        // un solo statement già analizzato (COM_STMT_EXECUTE): l'albero coi valori, senza rianalizzare il testo.
        // Le righe a blocchi anche in formato binario (P1.14), non con un cursore (restano per COM_STMT_FETCH)
        MwMark mk;
        mw_mark(o, &mk);
        QueryResult* r = prep && nst == 1 ? (cursor ? db_prepared_exec(prep, (const char* const*)lits, nlits)
                                                    : db_prepared_exec_stream(prep, (const char* const*)lits, nlits, &dsink)) : NULL;
        if (!r) {
            mw_rewind(o, &mk);                               // via del testo: niente di quanto già scritto
            r = !cursor ? db_execute_stream(one, &dsink) : db_execute(one);
        }
        free(msink.types);
        audit_stmt(s, &rs, user, one, r);
        {                                       // registro: le query dell'app, una per riga
            char det[160];
            if (!r || !r->success) snprintf(det, sizeof(det), "%.150s", r ? r->error : "out of memory");
            else if (r->streamed) snprintf(det, sizeof(det), "%lld row%s", r->streamed_rows, r->streamed_rows == 1 ? "" : "s");
            else if (r->num_cols > 0) snprintf(det, sizeof(det), "%d row%s", r->num_rows, r->num_rows == 1 ? "" : "s");
            else snprintf(det, sizeof(det), "%lld affected", r->rows_affected > 0 ? r->rows_affected : 0);
            log_entry(s, c->client, "mysql", "SQL", one, det, user, r && r->success ? 200 : 500, now_ms() - q0,
                      r && r->success ? (r->streamed ? (int)r->streamed_rows : r->num_rows) : 0);
        }
        sql[e] = saved;
        bool timeout = exec_timed_out(s);
        if (!r || !r->success || timeout) {
            my_error(o, timeout ? "Query execution was interrupted (time limit)" : r ? r->error : "out of memory");
            db_result_free(r);
            break;
        }
        unsigned st = my_status(*autocommit) | more;
        if (r->streamed) {                                // righe già nel buffer / sul file: manca l'EOF finale
            mw_eof(o, st);
            db_result_free(r);
            continue;
        }
        const char* cur = db_current_database();
        if (r->num_cols > 0 && cursor && k == last) {
            // le righe si leggono dopo, forse con un altro database corrente: i tipi delle colonne dal database di adesso
            if (!r->source_db[0] && cur) snprintf(r->source_db, sizeof(r->source_db), "%s", cur);
            mw_cursor_open(o, r, cur ? cur : "", st);
            *cursor = r;
            continue;
        }
        if (r->num_cols > 0) { if (binary) mw_resultset_binary(o, r, cur ? cur : "", st); else mw_resultset(o, r, cur ? cur : "", st); }
        else mw_ok_warn(o, (uint64_t)(r->rows_affected > 0 ? r->rows_affected : 0),
                        (uint64_t)(r->last_insert_id > 0 ? r->last_insert_id : 0), st,
                        (unsigned)db_last_warning_count(), NULL);
        db_result_free(r);
    }
    free(ranges);
}

// P1.17: una sola SELECT, anche dentro una transazione, senza prendere il motore in esclusiva: in parallelo con le
// letture delle altre connessioni (prima ogni comando di ogni connessione aspettava tutti gli altri). false = non
// adatta (più istruzioni, non una SELECT semplice, FOR UPDATE, SERIALIZABLE...): o resta vuoto e il chiamante usa la
// via normale.
static bool my_query_ro(SvServer* s, Conn* c, MwOut* o, char* sql, const char* user, DbSession* ds, bool autocommit, bool binary,
                        DbPrepared* prep, char* const* lits, int nlits) {
    const char* p = sql;
    while (isspace((unsigned char)*p)) p++;
    if (strncasecmp(p, "SELECT", 6) || !(isspace((unsigned char)p[6]) || p[6] == '(')) return false;
    SqlRange rg[2];
    int len = (int)strlen(sql), nst = sql_split(sql, len, rg, 2), ncode = 0;
    for (int k = 0; k < nst; k++) if (rg[k].has_code) ncode++;
    if (nst >= 2 && ncode != 1) return false;                // più istruzioni: via normale (una dopo l'altra)
    // anche dentro una transazione (P1.17): la SELECT legge la vista della transazione accanto alle altre letture
    unsigned st = (db_session_in_transaction(ds) ? MW_STATUS_IN_TRANS : 0) | (autocommit ? MW_STATUS_AUTOCOMMIT : 0);
    if (mw_client_noise(o, sql, st)) return true;           // SELECT @@variabili; azzera anche gli avvisi dei SET
    char dbn[128];
    db_session_db(ds, dbn, sizeof(dbn));
    MySink msink = { o, dbn, st, binary, NULL };
    DbRowSink dsink = { &msink, my_sink_begin, my_sink_rows };   // anche in formato binario (P1.14)
    bool refused = false;
    double q0 = now_ms();
    QueryResult* r = NULL;
    MwMark mk;
    mw_mark(o, &mk);
    if (prep) {                                               // l'albero già analizzato (P2.2), poi il testo
        r = db_session_read_prepared(ds, prep, (const char* const*)lits, nlits, user, s->cfg.timeout_ms, &dsink, &refused);
        if (refused) { db_result_free(r); r = NULL; refused = false; prep = NULL; mw_rewind(o, &mk); }
    }
    if (!prep) r = db_session_read(ds, sql, user, s->cfg.timeout_ms, &dsink, &refused);
    free(msink.types);
    if (refused) { db_result_free(r); mw_rewind(o, &mk); return false; }
    if (!r || !r->success) {                                  // le letture riuscite non vanno nel registro di audit
        Response rs = {0};
        snprintf(rs.client, sizeof(rs.client), "%s", c->client);
        mx_lock(&s->exec_mx);                                 // il file di audit si scrive con exec_mx (raro: errori)
        audit_stmt(s, &rs, user, sql, r);
        mx_unlock(&s->exec_mx);
    }
    char det[160];
    if (!r || !r->success) snprintf(det, sizeof(det), "%.150s", r ? r->error : "out of memory");
    else if (r->streamed) snprintf(det, sizeof(det), "%lld row%s", r->streamed_rows, r->streamed_rows == 1 ? "" : "s");
    else snprintf(det, sizeof(det), "%d row%s", r->num_rows, r->num_rows == 1 ? "" : "s");
    log_entry(s, c->client, "mysql", "SQL", sql, det, user, r && r->success ? 200 : 500, now_ms() - q0,
              r && r->success ? (r->streamed ? (int)r->streamed_rows : r->num_rows) : 0);
    if (!r || !r->success) my_error(o, r ? r->error : "out of memory");
    else if (r->streamed) mw_eof(o, st);
    else if (r->num_cols > 0) { if (binary) mw_resultset_binary(o, r, dbn, st); else mw_resultset(o, r, dbn, st); }
    else mw_ok(o, 0, 0, st, NULL);
    db_result_free(r);
    return true;
}

// P1.23: un solo UPDATE in autocommit nella corsia di scrittura: accanto agli UPDATE delle altre connessioni su altre
// tabelle, senza il motore in esclusiva. false = non adatto (db_session_write lo rifiuta): o resta vuoto e il
// chiamante usa la via normale
static bool my_query_wr(SvServer* s, Conn* c, MwOut* o, const char* sql, const char* user, DbSession* ds, bool autocommit) {
    const char* p = sql;
    while (isspace((unsigned char)*p)) p++;
    if (!autocommit || strncasecmp(p, "UPDATE", 6) || !isspace((unsigned char)p[6]) || db_session_in_transaction(ds)) return false;
    SqlRange rg[2];
    int nst = sql_split(sql, (int)strlen(sql), rg, 2), ncode = 0;
    for (int k = 0; k < nst; k++) if (rg[k].has_code) ncode++;
    if (ncode != 1) return false;                            // più istruzioni: via normale
    bool refused = false;
    double q0 = now_ms();
    QueryResult* r = db_session_write(ds, sql, user, &refused);
    if (refused) { db_result_free(r); return false; }
    if (s->audit) {                                          // le scritture vanno nel registro di audit
        Response rs = {0};
        snprintf(rs.client, sizeof(rs.client), "%s", c->client);
        mx_lock(&s->exec_mx);
        audit_stmt(s, &rs, user, sql, r);
        mx_unlock(&s->exec_mx);
    }
    char det[160];
    if (!r || !r->success) snprintf(det, sizeof(det), "%.150s", r ? r->error : "out of memory");
    else snprintf(det, sizeof(det), "%lld row%s", (long long)r->rows_affected, r->rows_affected == 1 ? "" : "s");
    log_entry(s, c->client, "mysql", "SQL", sql, det, user, r && r->success ? 200 : 500, now_ms() - q0,
              r && r->success ? (int)r->rows_affected : 0);
    if (!r || !r->success) my_error(o, r ? r->error : "out of memory");
    else mw_ok_warn(o, (uint64_t)(r->rows_affected > 0 ? r->rows_affected : 0), 0, MW_STATUS_AUTOCOMMIT,
                    (unsigned)db_last_warning_count(), NULL);
    db_result_free(r);
    return true;
}

// prepared statement di una connessione
typedef struct {
    uint32_t    id;
    char*       sql;
    int         nparams;
    uint8_t*    types;          // 2 byte per parametro, dall'ultimo EXECUTE che li ha mandati
    bool        types_set;
    MwLongData* ld;             // valori mandati con COM_STMT_SEND_LONG_DATA
    size_t      ld_total;       // byte arrivati per il prossimo EXECUTE, tutti i parametri (CR-M3)
    bool        ld_too_long;    // oltre max_body: il prossimo EXECUTE risponde 1153
    QueryResult* cur;           // cursore aperto (EXECUTE con CURSOR_TYPE_READ_ONLY) e prossima riga
    int         cur_pos;
    DbPrepared* prep;           // albero analizzato una volta (P2.2), al primo EXECUTE; NULL = col testo
    bool        prep_tried;
} MyStmt;

typedef struct { MyStmt* v; int n, cap; uint32_t next_id; bool autocommit; } MyStmts;   // + autocommit della connessione

#define MAX_STMTS 4096           // come max_prepared_stmt_count, ma per connessione

static void stmt_clear_ld(MyStmt* st) {
    for (int i = 0; st->ld && i < st->nparams; i++) { free(st->ld[i].p); st->ld[i] = (MwLongData){0}; }
    st->ld_total = 0;
    st->ld_too_long = false;
}

static void stmt_close_cursor(MyStmt* st) {
    db_result_free(st->cur);
    st->cur = NULL;
    st->cur_pos = 0;
}

static void stmt_free(MyStmt* st) {
    db_prepared_free(st->prep);
    st->prep = NULL;
    stmt_close_cursor(st);
    stmt_clear_ld(st);
    free(st->ld);
    free(st->types);
    free(st->sql);
}

static MyStmt* stmt_find(MyStmts* ss, uint32_t id) {
    for (int i = 0; i < ss->n; i++) if (ss->v[i].id == id) return &ss->v[i];
    return NULL;
}

static void stmt_close(MyStmts* ss, uint32_t id) {
    MyStmt* st = stmt_find(ss, id);
    if (!st) return;
    stmt_free(st);
    *st = ss->v[--ss->n];
}

static void stmts_free(MyStmts* ss) {
    for (int i = 0; i < ss->n; i++) stmt_free(&ss->v[i]);
    free(ss->v);
    *ss = (MyStmts){0};
}

static bool has_word(const char* s, const char* w) {
    size_t l = strlen(w);
    for (const char* p = s; *p; p++)
        if (!strncasecmp(p, w, l) && (p == s || (!isalnum((unsigned char)p[-1]) && p[-1] != '_')) &&
            !isalnum((unsigned char)p[l]) && p[l] != '_') return true;
    return false;
}

// istruzione che legge soltanto: per conoscere le colonne la si può eseguire già al PREPARE
static bool stmt_reads_only(const char* sql) {
    while (isspace((unsigned char)*sql) || *sql == '(') sql++;
    static const char* const W[] = { "SELECT", "WITH", "SHOW", "DESCRIBE", "DESC", "EXPLAIN", "VALUES", "TABLE" };
    for (size_t i = 0; i < sizeof(W) / sizeof(W[0]); i++) {
        size_t l = strlen(W[i]);
        if (!strncasecmp(sql, W[i], l) && !isalnum((unsigned char)sql[l]) && sql[l] != '_') {
            if (i == 1) return !has_word(sql, "INSERT") && !has_word(sql, "UPDATE") && !has_word(sql, "DELETE");
            return true;
        }
    }
    return false;
}

// COM_STMT_PREPARE: si contano i '?'; per una lettura si esegue l'istruzione con i parametri a NULL
// così il client conosce subito le colonne (mysqli_stmt_result_metadata, JDBC getMetaData)
static void my_prepare(MyStmts* ss, MwOut* o, const char* sql) {
    if (ss->n >= MAX_STMTS) { mw_err(o, 1461, "42000", "Too many prepared statements on this connection (max 4096): close the ones you do not need"); return; }
    const char* q = sql;
    while (isspace((unsigned char)*q)) q++;
    if (!*q) { mw_err(o, 1065, "42000", "Query was empty"); return; }
    LiSql li;
    if (li_parse(sql, &li)) {                              // il file lo deve chiedere il server a ogni esecuzione
        mw_err(o, 1295, "HY000", "This command is not supported in the prepared statement protocol yet");
        return;
    }
    int np = mw_count_params(sql);
    if (np > 65535) { mw_err(o, 1390, "HY000", "Prepared statement contains too many placeholders"); return; }
    if (ss->n == ss->cap) {
        int nc = ss->cap ? ss->cap * 2 : 8;
        MyStmt* nv = realloc(ss->v, sizeof(MyStmt) * (size_t)nc);
        if (!nv) { mw_err(o, 1105, "HY000", "out of memory"); return; }
        ss->v = nv;
        ss->cap = nc;
    }
    MyStmt st = { .id = ++ss->next_id, .sql = strdup(sql), .nparams = np };
    st.types = calloc((size_t)(np ? np : 1), 2);
    st.ld = calloc((size_t)(np ? np : 1), sizeof(MwLongData));
    if (!st.sql || !st.types || !st.ld) { stmt_free(&st); mw_err(o, 1105, "HY000", "out of memory"); return; }
    QueryResult* meta = NULL;
    if (stmt_reads_only(sql)) {
        // i '?' come NULL: stessa forma del risultato, quasi sempre senza righe da leggere
        // solo la descrizione: prima la SELECT veniva eseguita (due volte per ogni EXECUTE, e NEXTVAL, le
        // funzioni dell'utente e FOR UPDATE avevano effetto già al PREPARE)
        char* text = mw_with_nulls(sql);
        if (text && !mw_client_noise(&(MwOut){0}, text, 0)) meta = db_describe(text);
        free(text);
        if (meta && !meta->success) {                      // errore vero (tabella o colonna sbagliata): come MySQL
            my_error(o, meta->error);
            db_result_free(meta);
            stmt_free(&st);
            return;
        }
    }
    ss->v[ss->n++] = st;
    const char* cur = db_current_database();
    mw_prepare_ok(o, st.id, np, meta, cur ? cur : "", my_status(ss->autocommit));
    db_result_free(meta);
}

// (fuori dal motore: una SELECT senza cursore fuori da una transazione va in parallelo, P1.17; il resto entra nel
// motore qui, dopo il bind dei parametri, che si fa una volta sola: consuma i dati di COM_STMT_SEND_LONG_DATA)
static bool my_enter(SvServer* s, DbSession* ds);
static void my_leave(SvServer* s, DbSession* ds);
static void my_execute(SvServer* s, Conn* c, MyStmts* ss, MwOut* o, const uint8_t* p, size_t n, const char* user, DbSession* ds) {
    if (n < 5) { mw_err(o, 1835, "HY000", "Malformed COM_STMT_EXECUTE packet"); return; }
    uint32_t id = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    MyStmt* st = stmt_find(ss, id);
    if (!st) { mw_err(o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_execute"); return; }
    if (st->ld_too_long) {                                 // dati lunghi oltre il limite: buttati, come max_allowed_packet
        stmt_clear_ld(st);
        mw_err(o, 1153, "08S01", "Got a packet bigger than 'max_allowed_packet' bytes (COM_STMT_SEND_LONG_DATA)");
        return;
    }
    char err[160];
    char** lits = NULL;
    char* sql = mw_bind_execute(st->sql, p + 5, n - 5, st->nparams, st->types, &st->types_set, st->ld, &lits, err, sizeof(err));
    stmt_clear_ld(st);                                     // i dati lunghi valgono per un solo EXECUTE
    if (!sql) { mw_err(o, 1210, "HY000", err); return; }
    stmt_close_cursor(st);                                 // un nuovo EXECUTE chiude il cursore precedente
    if (!st->prep_tried) { st->prep = db_prepared_new(st->sql); st->prep_tried = true; }   // al primo EXECUTE
    bool want_cursor = (p[5] & 0x07) != 0;                 // CURSOR_TYPE_READ_ONLY / FOR_UPDATE / SCROLLABLE
    if (want_cursor || !my_query_ro(s, c, o, sql, user, ds, ss->autocommit, true, st->prep, lits, st->nparams)) {
        if (!my_enter(s, ds)) mw_err(o, 1205, "HY000", "Lock wait timeout exceeded: another session has an open transaction");
        else {
            if (!db_set_user(user)) mw_err(o, 1045, "28000", "The user no longer exists");
            else my_query_ex(s, c, o, sql, user, true, &ss->autocommit, want_cursor ? &st->cur : NULL, st->prep, lits, st->nparams);
            db_set_user(NULL);
            my_leave(s, ds);
        }
    }
    for (int i = 0; lits && i < st->nparams; i++) free(lits[i]);
    free(lits);
    free(sql);
}

// COM_STMT_SEND_LONG_DATA: stmt id, numero del parametro, un pezzo del valore (nessuna risposta)
static void my_long_data(MyStmts* ss, const uint8_t* p, size_t n, size_t max) {
    if (n < 7) return;
    uint32_t id = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
    unsigned k = (unsigned)p[5] | (unsigned)p[6] << 8;
    MyStmt* st = stmt_find(ss, id);
    if (!st || (int)k >= st->nparams) return;
    MwLongData* d = &st->ld[k];
    size_t add = n - 7;
    // tetto per statement (CR-M3): prima i pezzi si accumulavano senza limite fino all'EXECUTE
    if (st->ld_too_long || st->ld_total + add > max) {
        if (!st->ld_too_long) for (int i = 0; i < st->nparams; i++) { free(st->ld[i].p); st->ld[i] = (MwLongData){0}; }
        st->ld_too_long = true;
        return;
    }
    st->ld_total += add;
    char* q = realloc(d->p, d->n + add + 1);
    if (!q) return;
    memcpy(q + d->n, p + 7, add);
    d->p = q;
    d->n += add;
    d->p[d->n] = '\0';
    d->set = true;
}

// ── replica (P4.4) ──
// un evento del binlog in un pacchetto: 0x00 + evento (header + corpo + CRC)
static bool my_send_event(Conn* c, MwOut* o, const uint8_t* ev, uint32_t len) {
    mw_begin(o);
    mw_u8(o, 0);
    mw_bytes(o, ev, len);
    mw_end(o);
    return my_send(c, o);
}

// COM_BINLOG_DUMP: pos(4) flags(2) server_id(4) nome del file. Come MySQL: Rotate artificiale verso
// file:pos, il Format_desc del file (log_pos 0 se si parte oltre l'inizio), poi gli eventi; con
// BINLOG_DUMP_NON_BLOCK (flags & 1) un EOF alla fine, altrimenti si resta in attesa dei nuovi con un
// heartbeat ogni 15 s di silenzio. Ritorna false se la connessione va chiusa (come fa MySQL a dump finito).
static bool my_binlog_dump(SvServer* s, Conn* c, MwOut* o, DbSession* ds, const uint8_t* p, size_t n) {
    if (n < 11) { mw_err(o, 1064, "42000", "Malformed COM_BINLOG_DUMP packet"); return true; }
    int64_t pos = (int64_t)((uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24);
    bool nonblock = (p[5] & 1) != 0;
    char want[64] = "";
    size_t wl = n - 11;
    if (wl >= sizeof(want)) wl = sizeof(want) - 1;
    memcpy(want, p + 11, wl);
    want[wl] = '\0';

    // il file deve essere uno di quelli del binlog (nome vuoto: il primo)
    BlFile files[256];
    int nf = bl_list(files, 256);
    const char* file = NULL;
    for (int i = 0; i < nf && !file; i++)
        if (!want[0] || !strcmp(files[i].name, want)) file = files[i].name;
    if (!file) {
        mw_err(o, 1236, "HY000", "Could not find first log file name in binary log index file");
        return false;
    }
    if (pos < 4) pos = 4;
    if (!want[0]) pos = 4;

    proc_begin(s, c, ds, "Binlog Dump");
    set_timeout(c->fd, 60 * 1000);                           // un replica che non legge più si lascia andare
    uint8_t tmp[512];
    uint32_t tl = bl_make_rotate(file, pos, tmp, sizeof(tmp));
    bool ok = tl && my_send_event(c, o, tmp, tl);
    if (ok && pos > 4) {                                     // il Format_desc in testa al file
        BlReader* fr = bl_reader_open(file, 4, false);
        const uint8_t* ev; uint32_t el;
        if (fr && bl_reader_next(fr, &ev, &el, 0) == 1 && el > 19 && ev[4] == 15) {
            uint8_t* fde = malloc(el);
            ok = fde != NULL;
            if (ok) {
                memcpy(fde, ev, el);
                bl_event_zero_logpos(fde, el);
                ok = my_send_event(c, o, fde, el);
                free(fde);
            }
        } else ok = false;
        bl_reader_close(fr);
    }
    BlReader* r = ok ? bl_reader_open(file, pos, !nonblock) : NULL;
    if (ok && !r) ok = false;
    double idle_since = now_ms();
    char cur[64];
    sv_strlcpy(cur, sizeof(cur), file);
    while (ok && !s->stop && !(s->procs && s->procs[c->slot].kill_conn)) {
        const uint8_t* ev; uint32_t el;
        int got = bl_reader_next(r, &ev, &el, nonblock ? 0 : 500);
        if (got < 0) { ok = false; break; }
        if (got == 1) {
            if (strcmp(bl_reader_file(r), cur)) {            // file nuovo (anche senza ROTATE: il sorgente è ripartito)
                sv_strlcpy(cur, sizeof(cur), bl_reader_file(r));
                tl = bl_make_rotate(cur, 4, tmp, sizeof(tmp));   // come MySQL: un Rotate artificiale prima
                if (!tl || !my_send_event(c, o, tmp, tl)) { ok = false; break; }
            }
            ok = my_send_event(c, o, ev, el);
            idle_since = now_ms();
            continue;
        }
        if (nonblock) {                                      // tutto inviato
            mw_eof(o, 0);
            ok = my_send(c, o);
            break;
        }
        if (now_ms() - idle_since >= 15000) {
            tl = bl_make_heartbeat(bl_reader_file(r), bl_reader_pos(r), tmp, sizeof(tmp));
            ok = tl && my_send_event(c, o, tmp, tl);
            idle_since = now_ms();
        }
    }
    bl_reader_close(r);
    o->n = 0;
    proc_end(s, c);
    return false;
}

void serve_mysql(Conn* c) {
    db_set_mysql_mode(true);                     // questo thread serve solo la connessione MySQL
    db_set_lock_wait_hooks(lock_wait_leave, lock_wait_enter, c->s);
    SvServer* s = c->s;
    InBuf in = {0};
    MwOut o = {0};
    set_timeout(c->fd, 8 * 3600 * 1000);                 // wait_timeout di MySQL: 8 ore
    uint8_t scramble[20];
    char tok[48];
    if (!sv_random_token(tok, 20)) return;
    for (int i = 0; i < 20; i++) scramble[i] = (uint8_t)((tok[i] % 94) + 33);   // byte stampabili, mai 0
    mx_lock(&s->conn_mx);
    uint32_t id = ++s->mysql_ids;
    mx_unlock(&s->conn_mx);
    mw_handshake(&o, id, scramble, s->mysql_ssl);
    if (!my_send(c, &o)) { free(o.p); return; }

    MyPkt pk;
    if (!my_read(s, c, &in, &pk, 65536)) { free(o.p); free(in.data); return; }
    // richiesta SSL (32 byte con CLIENT_SSL): handshake TLS, poi il login arriva cifrato
    if (s->mysql_ssl && pk.n == 32 && (((uint32_t)pk.p[0] | (uint32_t)pk.p[1] << 8 | (uint32_t)pk.p[2] << 16 | (uint32_t)pk.p[3] << 24) & MW_CLIENT_SSL)) {
        free(pk.p);
        char terr[300];
        TlsCtx* t = sv_tls_ctx(s, terr, sizeof(terr));
        if (!t) fprintf(stderr, "[SegVault] MySQL SSL: %s\n", terr);
        c->mytls = t ? tls_accept(t, c->fd) : NULL;
        if (!c->mytls) { free(o.p); free(in.data); return; }
        if (!my_read(s, c, &in, &pk, 65536)) { tls_close(c->mytls); c->mytls = NULL; free(o.p); free(in.data); return; }
    }
    MwLogin lg;
    bool parsed = mw_parse_login(pk.p, pk.n, &lg);
    o.seq = (uint8_t)(pk.seq + 1);
    free(pk.p);
    if (!parsed) {
        atomic_fetch_add(&s->my_aborted, 1);
        mw_err(&o, 1043, "08S01", "Bad handshake (protocol 4.1 required)"); my_send(c, &o); free(o.p); free(in.data); return;
    }
    char user[64], why[300];
    double lwait = login_blocked(s, lg.user, c->client);
    int lr = -1;
    if (lwait > 0) snprintf(why, sizeof(why), "Too many wrong passwords for user '%.63s': try again in %.0f s", lg.user, lwait / 1000.0 + 0.999);
    else lr = my_login(s, c, &in, &o, &lg, scramble, user, sizeof(user), why, sizeof(why));
    if (lr != 1) {
        char m[400];
        if (lr == -1 && why[0]) snprintf(m, sizeof(m), "%s", why);
        else snprintf(m, sizeof(m), "Access denied for user '%.63s' (using password: %s)", lg.user, lg.auth_len ? "YES" : "NO");
        if (lwait <= 0) { login_failed(s, lg.user, c->client); sleep_ms(300); }   // rallenta i tentativi
        atomic_fetch_add(&s->my_aborted, 1);
        mw_err(&o, 1045, "28000", m);
        my_send(c, &o);
        if (!s->cfg.quiet) fprintf(stderr, "%s mysql login refused for '%s'\n", c->client, lg.user);
        free(o.p); free(in.data);
        return;
    }
    login_succeeded(s, lg.user, c->client);
    // limiti di connessioni (P4.29). shortcut: valgono solo qui, non per le richieste HTTP (senza connessione)
    if (!db_user_conn_open(user, why, sizeof(why))) { my_error(&o, why); my_send(c, &o); free(o.p); free(in.data); return; }
    DbSession* ds = db_session_new();                      // P1.17: il login non aspetta il motore
    if (!ds) { db_user_conn_close(user); mw_err(&o, 1040, "08004", "Too many connections"); my_send(c, &o); free(o.p); free(in.data); return; }
    const char* first_db = lg.db[0] ? lg.db : s->default_db;
    bool ok = true;
    if (first_db && first_db[0]) {
        char uerr[300];
        if (!sv_name_ok(first_db) || strlen(first_db) >= SV_MAX_NAME_LEN) { my_error(&o, "Unknown database (invalid name)"); ok = false; }
        else if (!db_session_use(ds, first_db, user, uerr, sizeof(uerr))) { my_error(&o, uerr); ok = false; }
    }
    MyStmts stmts = { .autocommit = true };
    if (s->procs) {                                        // voce di SHOW PROCESSLIST, flag di KILL QUERY
        mx_lock(&s->conn_mx);
        MyProc* pr = &s->procs[c->slot];
        memset(pr->user, 0, sizeof(pr->user));
        pr->used = true; pr->busy = false; pr->kill_conn = false;
        pr->id = id;
        snprintf(pr->user, sizeof(pr->user), "%s", user);
        snprintf(pr->host, sizeof(pr->host), "%s:%d", c->client, c->client_port);
        pr->since = now_ms();
        pr->info[0] = pr->db[0] = '\0';
        atomic_store(&pr->cancel, 0);
        mx_unlock(&s->conn_mx);
        db_set_thread_cancel(&pr->cancel);
    }
    if (ok) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
    else if (!o.n) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded");
    if (!my_send(c, &o) || !ok) goto done;
    if (!s->cfg.quiet) fprintf(stderr, "%s mysql login '%s'\n", c->client, user[0] ? user : "root");

    size_t max = s->cfg.max_body ? s->cfg.max_body : (16u << 20);
    while (!s->stop && my_read(s, c, &in, &pk, max)) {
        o.seq = (uint8_t)(pk.seq + 1);
        uint8_t cmd = pk.n ? pk.p[0] : 0;
        if (cmd == MW_COM_QUIT) { free(pk.p); break; }
        if (cmd == MW_COM_PING) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
        else if (cmd == MW_COM_FIELD_LIST) mw_eof(&o, MW_STATUS_AUTOCOMMIT);
        else if (cmd == MW_COM_STMT_CLOSE) {               // nessuna risposta
            if (pk.n >= 5) stmt_close(&stmts, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24);
        } else if (cmd == MW_COM_STMT_SEND_LONG_DATA) my_long_data(&stmts, pk.p, pk.n, max);   // nessuna risposta
        else if (cmd == MW_COM_STMT_RESET) {
            MyStmt* st = pk.n >= 5 ? stmt_find(&stmts, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24) : NULL;
            if (!st) mw_err(&o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_reset");
            else { stmt_clear_ld(st); stmt_close_cursor(st); mw_ok(&o, 0, 0, my_status(stmts.autocommit), NULL); }
        } else if (cmd == MW_COM_STMT_FETCH) {                 // righe dal cursore (già calcolate): niente motore
            uint32_t sid = pk.n >= 9 ? (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24 : 0;
            uint32_t cnt = pk.n >= 9 ? (uint32_t)pk.p[5] | (uint32_t)pk.p[6] << 8 | (uint32_t)pk.p[7] << 16 | (uint32_t)pk.p[8] << 24 : 0;
            MyStmt* st = sid ? stmt_find(&stmts, sid) : NULL;
            char em[96];
            snprintf(em, sizeof(em), "The statement (%u) has no open cursor.", (unsigned)sid);
            if (!st) mw_err(&o, 1243, "HY000", "Unknown prepared statement handler given to mysqld_stmt_fetch");
            else if (!st->cur) mw_err(&o, 1421, "HY000", em);
            else mw_cursor_fetch(&o, st->cur, &st->cur_pos, cnt ? cnt : 1, my_status(stmts.autocommit));
        } else if (cmd == MW_COM_STATISTICS) {              // una riga di testo, come mysqladmin status
            SvStats stt;
            sv_server_stats(s, &stt);
            char line[200];
            int ll = snprintf(line, sizeof(line), "Uptime: %.0f  Threads: %d  Questions: %lld  Slow queries: %lld  Opens: 0  Open tables: 0",
                              stt.uptime_s, stt.connections, stt.requests, stt.slow_queries);
            mw_begin(&o);
            mw_bytes(&o, line, (size_t)ll);
            mw_end(&o);
        } else if (cmd == MW_COM_SET_OPTION) {              // multi-statements on / off: sempre ammessi
            mw_eof(&o, my_status(stmts.autocommit));
        } else if (cmd == MW_COM_CHANGE_USER) {             // nuovo utente sulla stessa connessione (pool di JDBC)
            size_t pos = 1;
            MwLogin nl;
            memset(&nl, 0, sizeof(nl));
            while (pos < pk.n && pk.p[pos] && pos - 1 < sizeof(nl.user) - 1) { nl.user[pos - 1] = (char)pk.p[pos]; pos++; }
            while (pos < pk.n && pk.p[pos]) pos++;
            pos++;
            size_t al = pos < pk.n ? pk.p[pos++] : 0;
            if (pos + al > pk.n) al = 0;
            if (al > sizeof(nl.auth)) al = sizeof(nl.auth);
            memcpy(nl.auth, pk.p + pos, al);
            nl.auth_len = al;
            pos += al;
            size_t dk = 0;
            while (pos < pk.n && pk.p[pos] && dk < sizeof(nl.db) - 1) nl.db[dk++] = (char)pk.p[pos++];
            while (pos < pk.n && pk.p[pos]) pos++;
            pos++;
            pos += 2;                                      // set di caratteri
            size_t pk2 = 0;                                // plugin di autenticazione (se il client lo manda)
            while (pos < pk.n && pk.p[pos] && pk2 < sizeof(nl.plugin) - 1) nl.plugin[pk2++] = (char)pk.p[pos++];
            char nu[64], why2[300];
            double w2 = login_blocked(s, nl.user, c->client);
            int lr2 = w2 > 0 ? -1 : my_login(s, c, &in, &o, &nl, scramble, nu, sizeof(nu), why2, sizeof(why2));
            if (lr2 != 1) {
                if (w2 <= 0) login_failed(s, nl.user, c->client);
                mw_err(&o, 1045, "28000", "Access denied for the new user");
                my_send(c, &o);
                free(pk.p);
                break;                                     // come MySQL: la connessione si chiude
            }
            if (!db_user_conn_open(nu, why2, sizeof(why2))) { my_error(&o, why2); my_send(c, &o); free(pk.p); break; }
            bool chg_ok = true;
            if (!my_enter(s, ds)) chg_ok = false;
            else {
                if (db_session_in_transaction(ds)) db_rollback();   // lo stato della sessione riparte da capo
                stmts_free(&stmts);
                stmts.autocommit = true;
                if (nl.db[0]) {
                    db_set_user(nu);
                    QueryResult* r = my_use_db(nl.db);
                    if (!r || !r->success) { my_error(&o, r ? r->error : "out of memory"); chg_ok = false; }
                    db_result_free(r);
                    db_set_user(NULL);
                }
                my_leave(s, ds);
            }
            db_user_conn_close(chg_ok ? user : nu);        // la connessione resta contata per un utente solo
            if (chg_ok) {
                snprintf(user, sizeof(user), "%s", nu);
                if (s->procs) { mx_lock(&s->conn_mx); snprintf(s->procs[c->slot].user, sizeof(s->procs[c->slot].user), "%s", nu); mx_unlock(&s->conn_mx); }
                mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
            } else if (!o.n) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded");
        } else if (cmd == MW_COM_PROCESS_KILL && pk.n >= 5) {     // COM_PROCESS_KILL id: come KILL CONNECTION id
            my_kill(s, c, &o, user, (uint32_t)pk.p[1] | (uint32_t)pk.p[2] << 8 | (uint32_t)pk.p[3] << 16 | (uint32_t)pk.p[4] << 24, false);
        } else if (cmd == MW_COM_QUERY && pk.n >= 1 && (pk.p[pk.n] = 0, my_admin_cmd(s, c, &o, (char*)pk.p + 1, user))) {
            // KILL / SHOW PROCESSLIST: risposta già in o (senza entrare nel motore)
        } else if (cmd == MW_COM_QUERY || cmd == MW_COM_INIT_DB || cmd == MW_COM_RESET_CONNECTION ||
                   cmd == MW_COM_STMT_PREPARE || cmd == MW_COM_STMT_EXECUTE) {
            proc_begin(s, c, ds, cmd == MW_COM_QUERY ? (pk.p[pk.n] = 0, (char*)pk.p + 1) : cmd == MW_COM_STMT_EXECUTE ? "(prepared statement)" : "");
            char uerr[300];
            char* li_sql = NULL;
            char* li_tmp = NULL;
            const char* qsql = (char*)pk.p + 1;             // solo per COM_QUERY: testo eseguito (o file temporaneo)
            if (cmd == MW_COM_QUERY) {
                pk.p[pk.n] = 0;
                int li = my_local_infile(s, c, &in, &o, (char*)pk.p + 1, lg.caps, &li_sql, &li_tmp);
                if (li < 0) goto mysql_command_done;
                if (li > 0) qsql = li_sql;
            }
            if (cmd == MW_COM_QUERY && my_query_ro(s, c, &o, (char*)qsql, user, ds, stmts.autocommit, false, NULL, NULL, 0)) {
                // letta in parallelo (P1.17)
            } else if (cmd == MW_COM_QUERY && !li_tmp && my_query_wr(s, c, &o, qsql, user, ds, stmts.autocommit)) {
                // scritta nella corsia (P1.23)
            } else if (cmd == MW_COM_STMT_EXECUTE) {          // entra nel motore da sé, se serve (P1.17)
                my_execute(s, c, &stmts, &o, pk.p, pk.n, user, ds);
            } else if (cmd == MW_COM_INIT_DB) {               // USE senza il motore in esclusiva (P1.17)
                pk.p[pk.n] = 0;
                const char* nm = (const char*)pk.p + 1;
                if (sv_name_ok(nm) && strlen(nm) < SV_MAX_NAME_LEN && db_session_use(ds, nm, user, uerr, sizeof(uerr)))
                    mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                else my_error(&o, sv_name_ok(nm) && strlen(nm) < SV_MAX_NAME_LEN ? uerr : "Unknown database (invalid name)");
            } else if (!my_enter(s, ds)) mw_err(&o, 1205, "HY000", "Lock wait timeout exceeded: another session has an open transaction");
            else {
                if (!db_set_user(user)) mw_err(&o, 1045, "28000", "The user no longer exists");
                else if (cmd == MW_COM_QUERY) {
                    char* sql = (char*)qsql;
                    pk.p[pk.n] = 0;
                    if (li_tmp) db_client_local_infile(true);
                    my_query(s, c, &o, sql, user, false, &stmts.autocommit);
                    if (li_tmp) db_client_local_infile(false);
                } else if (cmd == MW_COM_STMT_PREPARE) {
                    pk.p[pk.n] = 0;
                    my_prepare(&stmts, &o, (char*)pk.p + 1);
                } else if (cmd == MW_COM_INIT_DB) {
                    QueryResult* r = my_use_db((char*)pk.p + 1);
                    if (r && r->success) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                    else my_error(&o, r ? r->error : "out of memory");
                    db_result_free(r);
                } else {                                   // COM_RESET_CONNECTION: transazione annullata
                    if (in_transaction()) db_rollback();
                    stmts_free(&stmts);
                    stmts.autocommit = true;
                    mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
                }
                db_set_user(NULL);
                my_leave(s, ds);
            }
        mysql_command_done:
            free(li_sql);
            if (li_tmp) { remove(li_tmp); free(li_tmp); }
            proc_end(s, c);
        } else if (cmd == MW_COM_REGISTER_SLAVE || cmd == MW_COM_BINLOG_DUMP) {
            if (!(!user[0] || auth_is_admin(user)))
                mw_err(&o, 1227, "42000", "Access denied; you need (at least one of) the REPLICATION SLAVE privilege(s) for this operation");
            else if (cmd == MW_COM_REGISTER_SLAVE) mw_ok(&o, 0, 0, MW_STATUS_AUTOCOMMIT, NULL);
            else if (!my_binlog_dump(s, c, &o, ds, pk.p, pk.n)) {
                if (o.n) my_send(c, &o);
                free(pk.p);
                break;
            }
        } else mw_err(&o, 1047, "08S01", "Unknown command");
        free(pk.p);
        if (o.n && !my_send(c, &o)) break;
        // transazione aperta: la connessione muta per MYSQL_TX_IDLE_MS si chiude e la transazione si annulla
        set_timeout(c->fd, db_session_in_transaction(ds) ? MYSQL_TX_IDLE_MS : 8 * 3600 * 1000);
    }
done:
    if (s->procs) { mx_lock(&s->conn_mx); s->procs[c->slot].used = false; mx_unlock(&s->conn_mx); db_set_thread_cancel(NULL); }
    db_user_conn_close(user);
    stmts_free(&stmts);
    mx_lock(&s->exec_mx);
    db_session_end(ds);                                    // una transazione lasciata aperta viene annullata
    mx_unlock(&s->exec_mx);
    free(o.p);
    free(in.data);
}
