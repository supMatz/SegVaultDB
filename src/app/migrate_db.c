// P4.13: i database di XAMPP / Laragon / UniServerZ presi con il protocollo MySQL (vedi migrate.h)
#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include "../server/mysql_client.h"
  #include <windows.h>
  #define BADS INVALID_SOCKET
  #define sclose closesocket
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <signal.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <sys/wait.h>
  #include <fcntl.h>
  #include <unistd.h>
  #include "../server/mysql_client.h"
  #define BADS (-1)
  #define sclose close
#endif
#include "migrate.h"
#include "../platform_compat.h"
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

// ── elenchi di nomi (una colonna di un risultato) ──
typedef struct { char** v; int n, cap; int col; const char* only; int only_col; Mc* m; } Names;

static bool names_row(void* ud, int nc, const McCol* c, const char* const* v, const size_t* l) {
    (void)c;
    Names* s = ud;
    if (s->col >= nc || !v[s->col]) return true;
    if (s->only && (s->only_col >= nc || !v[s->only_col] || strlen(s->only) != l[s->only_col] ||
                    strncasecmp(s->only, v[s->only_col], l[s->only_col]))) return true;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 32;
        char** nv = realloc(s->v, (size_t)cap * sizeof(*nv));
        if (!nv) { snprintf(s->m->err, sizeof(s->m->err), "out of memory"); return false; }
        s->v = nv; s->cap = cap;
    }
    char* d = malloc(l[s->col] + 1);
    if (!d) { snprintf(s->m->err, sizeof(s->m->err), "out of memory"); return false; }
    memcpy(d, v[s->col], l[s->col]); d[l[s->col]] = '\0';
    s->v[s->n++] = d;
    return true;
}

static void names_free(Names* s) { for (int i = 0; i < s->n; i++) free(s->v[i]); free(s->v); memset(s, 0, sizeof(*s)); }

// la colonna col di ogni riga (solo quelle con only nella colonna only_col, se only non è NULL)
static bool list(Mc* m, const char* sql, int col, const char* only, int only_col, Names* out) {
    memset(out, 0, sizeof(*out));
    out->col = col; out->only = only; out->only_col = only_col; out->m = m;
    if (mc_query(m, sql, names_row, out)) return true;
    names_free(out);
    return false;
}

// `nome` con i ` raddoppiati, e 'testo' con ' e \ protetti (in buffer di dimensione fissa: i nomi MySQL sono corti)
static const char* qid(char* out, size_t on, const char* s) {
    size_t k = 0;
    out[k++] = '`';
    for (; *s && k + 3 < on; s++) { if (*s == '`') out[k++] = '`'; out[k++] = *s; }
    out[k++] = '`'; out[k] = '\0';
    return out;
}
static const char* qstr(char* out, size_t on, const char* s) {
    size_t k = 0;
    out[k++] = '\'';
    for (; *s && k + 3 < on; s++) { if (*s == '\'' || *s == '\\') out[k++] = '\\'; out[k++] = *s; }
    out[k++] = '\''; out[k] = '\0';
    return out;
}

// ── righe di una tabella come INSERT a blocchi di circa 1 MB ──
typedef struct { FILE* f; const char* head; size_t stmt; long long rows; } Ins;

static bool numeric_type(uint8_t t) { return t <= 5 || t == 8 || t == 9 || t == 13 || t == 246; }

static bool ins_row(void* ud, int nc, const McCol* c, const char* const* v, const size_t* l) {
    Ins* s = ud;
    if (s->stmt == 0) { fputs(s->head, s->f); s->stmt = strlen(s->head); }
    else { fputc(',', s->f); s->stmt++; }
    fputc('(', s->f);
    for (int i = 0; i < nc; i++) {
        if (i) fputc(',', s->f);
        if (!v[i]) { fputs("NULL", s->f); s->stmt += 5; continue; }
        uint8_t t = c[i].type;
        if (numeric_type(t)) { fwrite(v[i], 1, l[i], s->f); s->stmt += l[i] + 1; continue; }
        if (t == 16 && l[i] <= 8) {   // BIT(n) arriva come byte big-endian: il numero, non una stringa binaria
            unsigned long long b = 0;
            for (size_t k = 0; k < l[i]; k++) b = b << 8 | (unsigned char)v[i][k];
            s->stmt += (size_t)fprintf(s->f, "%llu", b) + 1;
            continue;
        }
        bool bin = t == 16 || t == 255 || (c[i].charset == 63 && (t == 15 || t == 253 || t == 254 || (t >= 249 && t <= 252)));
        if (bin) {
            if (!l[i]) { fputs("''", s->f); s->stmt += 3; continue; }
            fputs("0x", s->f);
            for (size_t k = 0; k < l[i]; k++) fprintf(s->f, "%02x", (unsigned char)v[i][k]);
            s->stmt += 2 * l[i] + 3;
            continue;
        }
        fputc('\'', s->f);
        for (size_t k = 0; k < l[i]; k++) {
            char ch = v[i][k];
            switch (ch) {
                case '\0': fputs("\\0", s->f); break;
                case '\'': fputs("\\'", s->f); break;
                case '\\': fputs("\\\\", s->f); break;
                case '\n': fputs("\\n", s->f); break;
                case '\r': fputs("\\r", s->f); break;
                case 26:   fputs("\\Z", s->f); break;
                default:   fputc(ch, s->f);
            }
        }
        fputc('\'', s->f);
        s->stmt += l[i] + 3;
    }
    fputc(')', s->f);
    s->rows++;
    if (s->stmt > (1u << 20)) { fputs(";\n", s->f); s->stmt = 0; }
    return !ferror(s->f);
}

#define REP(...) do { if (report) fprintf(report, __VA_ARGS__); } while (0)

// testo di SHOW CREATE ... (colonna col), scritto come statement; body: tra DELIMITER ;; (procedure, trigger, eventi)
static bool show_create(Mc* m, const char* what, const char* qname, int col, bool body, FILE* out, FILE* report) {
    char sql[700];
    snprintf(sql, sizeof(sql), "SHOW CREATE %s %s", what, qname);
    Names r;
    bool ok = list(m, sql, col, NULL, 0, &r);
    if (!ok || r.n != 1) {
        REP("  %s %s not copied: %s\n", what, qname, ok ? "no definition" : m->err);
        names_free(&r);
        return false;
    }
    if (body) fprintf(out, "DELIMITER ;;\n%s;;\nDELIMITER ;\n", r.v[0]);
    else fprintf(out, "%s;\n", r.v[0]);
    names_free(&r);
    return true;
}

static const char* const SYSTEM_DBS[] = { "information_schema", "mysql", "performance_schema", "sys", "phpmyadmin", "test" };

static bool skipped_db(const char* d, const char* const* skip, int nskip, const char** why) {
    for (size_t i = 0; i < sizeof(SYSTEM_DBS) / sizeof(*SYSTEM_DBS); i++)
        if (!strcasecmp(d, SYSTEM_DBS[i])) { *why = "system database of the old server"; return true; }
    for (int i = 0; i < nskip; i++) if (!strcasecmp(d, skip[i])) { *why = "a database with this name is already in SegVault"; return true; }
    return false;
}

// SHOW STATUS-like elenchi di oggetti di db: nome in col (solo le righe con Db = db se dbcol >= 0)
static int objects(Mc* m, FILE* out, FILE* report, const char* list_sql, int col, const char* db, int dbcol,
                   const char* what, int create_col) {
    Names o;
    if (!list(m, list_sql, col, dbcol >= 0 ? db : NULL, dbcol, &o)) { REP("  %ss not read: %s\n", what, m->err); return 0; }
    int done = 0;
    for (int i = 0; i < o.n; i++) {
        char q[300];
        done += show_create(m, what, qid(q, sizeof(q), o.v[i]), create_col, true, out, report);
    }
    names_free(&o);
    return done;
}

static bool has_ci(const char* h, const char* w) {   // strcasestr non c'è su Windows
    for (size_t wl = strlen(w); *h; h++) if (!strncasecmp(h, w, wl)) return true;
    return false;
}

static bool dump_table(Mc* m, const char* t, FILE* out, FILE* report, MigDbStats* st) {
    char qt[300], sql[700];
    qid(qt, sizeof(qt), t);
    fprintf(out, "\nDROP TABLE IF EXISTS %s;\n", qt);
    if (!show_create(m, "TABLE", qt, 1, false, out, report)) return false;
    // le colonne generate non si scrivono (le ricalcola il nuovo server): elenco esplicito delle altre
    Names cols, extra;
    snprintf(sql, sizeof(sql), "SHOW COLUMNS FROM %s", qt);
    if (!list(m, sql, 0, NULL, 0, &cols)) { REP("  table %s: columns not read: %s\n", qt, m->err); return false; }
    if (!list(m, sql, 5, NULL, 0, &extra)) { names_free(&cols); REP("  table %s: columns not read: %s\n", qt, m->err); return false; }
    size_t cap = 64;
    for (int i = 0; i < cols.n; i++) cap += 2 * strlen(cols.v[i]) + 4;
    char* sel = malloc(cap); char* head = malloc(cap + strlen(qt) + 32);
    bool ok = sel && head;
    if (ok) {
        size_t k = 0;
        for (int i = 0; i < cols.n; i++) {
            const char* x = i < extra.n ? extra.v[i] : "";
            // VIRTUAL / STORED / PERSISTENT GENERATED (DEFAULT_GENERATED di MySQL 8 è una colonna vera)
            if (has_ci(x, "VIRTUAL") || has_ci(x, "STORED") || has_ci(x, "PERSISTENT")) continue;
            char q[300];
            k += (size_t)snprintf(sel + k, cap - k, "%s%s", k ? "," : "", qid(q, sizeof(q), cols.v[i]));
        }
        if (!k) { ok = false; REP("  table %s: no columns to copy\n", qt); }
        else {
            snprintf(head, cap + strlen(qt) + 32, "INSERT INTO %s (%s) VALUES ", qt, sel);
            char* q = malloc(k + strlen(qt) + 32);
            if (!q) ok = false;
            else {
                snprintf(q, k + strlen(qt) + 32, "SELECT %s FROM %s", sel, qt);
                Ins in = { out, head, 0, 0 };
                ok = mc_query(m, q, ins_row, &in);
                if (in.stmt) fputs(";\n", out);
                if (!ok) REP("  table %s: rows not read: %s\n", qt, ferror(out) ? "cannot write the dump file" : m->err);
                st->rows += in.rows;
                free(q);
            }
        }
    }
    free(sel); free(head);
    names_free(&cols); names_free(&extra);
    return ok;
}

static bool dump_all(Mc* m, const char* const* skip, int nskip, FILE* out, FILE* report, MigDbStats* st) {
    Names dbs;
    if (!list(m, "SHOW DATABASES", 0, NULL, 0, &dbs)) return false;
    fprintf(out, "-- MySQL dump taken by SegVault from %s\n/*!40101 SET NAMES utf8mb4 */;\nSET FOREIGN_KEY_CHECKS=0;\n", m->version);
    for (int d = 0; d < dbs.n; d++) {
        const char* db = dbs.v[d], *why;
        char qd[300], sdb[300], sql[800];
        if (skipped_db(db, skip, nskip, &why)) { REP("database %s skipped: %s\n", db, why); continue; }
        qid(qd, sizeof(qd), db); qstr(sdb, sizeof(sdb), db);
        snprintf(sql, sizeof(sql), "USE %s", qd);
        if (!mc_query(m, sql, NULL, NULL)) { REP("database %s skipped: %s\n", db, m->err); st->failed++; continue; }
        fprintf(out, "\nCREATE DATABASE IF NOT EXISTS %s;\nUSE %s;\n", qd, qd);
        st->databases++;
        REP("database %s\n", db);
        Names tabs = {0}, kinds = {0};
        if (!list(m, "SHOW FULL TABLES", 0, NULL, 0, &tabs) || !list(m, "SHOW FULL TABLES", 1, NULL, 0, &kinds)) {
            REP("  tables not read: %s\n", m->err); st->failed++;
            names_free(&tabs);
            continue;
        }
        // le tabelle prima, poi le viste (che le usano)
        for (int i = 0; i < tabs.n; i++)
            if (i >= kinds.n || strcasecmp(kinds.v[i], "VIEW")) { if (dump_table(m, tabs.v[i], out, report, st)) st->tables++; else st->failed++; }
        // shortcut: le viste vanno in ordine alfabetico; una vista che ne usa una dopo di lei fallisce all'import
        // (segnalata con --force): per farlo bene, ordinare per dipendenze come mysqldump con le tabelle segnaposto
        for (int i = 0; i < tabs.n && i < kinds.n; i++)
            if (!strcasecmp(kinds.v[i], "VIEW")) {
                char qv[300];
                fprintf(out, "\nDROP VIEW IF EXISTS %s;\n", qid(qv, sizeof(qv), tabs.v[i]));
                if (show_create(m, "VIEW", qv, 1, false, out, report)) st->views++; else st->failed++;
            }
        names_free(&tabs); names_free(&kinds);
        snprintf(sql, sizeof(sql), "SHOW PROCEDURE STATUS WHERE Db = %s", sdb);
        st->routines += objects(m, out, report, sql, 1, db, 0, "PROCEDURE", 2);
        snprintf(sql, sizeof(sql), "SHOW FUNCTION STATUS WHERE Db = %s", sdb);
        st->routines += objects(m, out, report, sql, 1, db, 0, "FUNCTION", 2);
        st->triggers += objects(m, out, report, "SHOW TRIGGERS", 0, db, -1, "TRIGGER", 2);
        st->events += objects(m, out, report, "SHOW EVENTS", 1, db, -1, "EVENT", 3);
    }
    names_free(&dbs);
    fputs("\nSET FOREIGN_KEY_CHECKS=1;\n", out);
    return !ferror(out);
}

// ── il server dell'installazione: dove sono mysqld e la sua configurazione, avvio e arresto ──
static bool file_ok(const char* f) { struct stat s; return stat(f, &s) == 0 && S_ISREG(s.st_mode); }

static void msleep(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
#endif
}

// la cartella più recente (per nome) sotto dir: Laragon tiene le versioni in bin/mysql/mysql-8.0.30-winx64 ecc.
static bool newest_sub(const char* dir, char* out, size_t on) {
    DIR* d = opendir(dir);
    if (!d) return false;
    char best[256] = "";
    for (struct dirent* e; (e = readdir(d)); )
        if (e->d_name[0] != '.' && strcmp(e->d_name, best) > 0) snprintf(best, sizeof(best), "%s", e->d_name);
    closedir(d);
    if (!best[0]) return false;
    snprintf(out, on, "%s/%s", dir, best);
    return true;
}

// mysqld e il suo my.ini / my.cnf per l'installazione in p; port: quella di [mysqld] (3306 se non c'è)
static bool find_mysqld(const MigPlan* p, char* exe, char* ini, size_t on, int* port) {
    char base[1200] = "";
    static const char* const EXE[] = { "bin/mysqld.exe", "bin/mysqld_z.exe", "bin/mariadbd.exe", "bin/mysqld" };
    static const char* const INI[] = { "bin/my.ini", "my.ini", "my.cnf" };
    exe[0] = ini[0] = '\0';
    if (p->kind == MIG_XAMPP) {
        snprintf(base, sizeof(base), "%s/mysql", p->root);
        char lampp[1200];
        snprintf(lampp, sizeof(lampp), "%s/sbin/mysqld", p->root);    // XAMPP per Linux (/opt/lampp)
        if (file_ok(lampp)) { snprintf(exe, on, "%s", lampp); snprintf(ini, on, "%s/etc/my.cnf", p->root); }
    } else if (p->kind == MIG_UNISERVER) snprintf(base, sizeof(base), "%s/core/mysql", p->root);
    else if (p->kind == MIG_LARAGON) {
        char d[1100];
        snprintf(d, sizeof(d), "%s/bin/mysql", p->root);
        if (!newest_sub(d, base, sizeof(base))) { snprintf(d, sizeof(d), "%s/bin/mariadb", p->root); newest_sub(d, base, sizeof(base)); }
    }
    for (size_t i = 0; !exe[0] && base[0] && i < sizeof(EXE) / sizeof(*EXE); i++) {
        char f[1300]; snprintf(f, sizeof(f), "%s/%s", base, EXE[i]);
        if (file_ok(f)) snprintf(exe, on, "%s", f);
    }
    for (size_t i = 0; !ini[0] && base[0] && i < sizeof(INI) / sizeof(*INI); i++) {
        char f[1300]; snprintf(f, sizeof(f), "%s/%s", base, INI[i]);
        if (file_ok(f)) snprintf(ini, on, "%s", f);
    }
    if (ini[0] && !file_ok(ini)) ini[0] = '\0';
    *port = 3306;
    FILE* f = ini[0] ? fopen(ini, "r") : NULL;
    bool in = false;
    for (char line[512]; f && fgets(line, sizeof(line), f); ) {
        char* s = line + strspn(line, " \t");
        if (*s == '[') { in = !strncasecmp(s, "[mysqld]", 8); continue; }
        int v;
        if (in && !strncasecmp(s, "port", 4) && sscanf(s + 4 + strspn(s + 4, " \t"), "= %d", &v) == 1 && v > 0 && v < 65536) *port = v;
    }
    if (f) fclose(f);
    return exe[0] != '\0';
}

static int free_port(void) {
    mc_net_init();
    msock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == BADS) return 0;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    int port = bind(s, (struct sockaddr*)&a, sizeof(a)) == 0 && getsockname(s, (struct sockaddr*)&a, &al) == 0 ? ntohs(a.sin_port) : 0;
    sclose(s);
    return port;
}

#ifdef _WIN32
typedef HANDLE Proc;
#define NOPROC NULL
#else
typedef pid_t Proc;
#define NOPROC 0
#endif

// mysqld della vecchia installazione su 127.0.0.1:port, con la sua configurazione (i suoi dati restano dove sono)
static Proc start_mysqld(const char* exe, const char* ini, int port) {
    char a1[1200], a2[32];
    snprintf(a1, sizeof(a1), "--defaults-file=%s", ini);
    snprintf(a2, sizeof(a2), "--port=%d", port);
#ifdef _WIN32
    char cmd[3000];
    if (ini[0]) snprintf(cmd, sizeof(cmd), "\"%s\" \"%s\" %s --bind-address=127.0.0.1", exe, a1, a2);
    else snprintf(cmd, sizeof(cmd), "\"%s\" %s --bind-address=127.0.0.1", exe, a2);
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return NOPROC;
    CloseHandle(pi.hThread);
    return pi.hProcess;
#else
    // shortcut: mysqld rifiuta di partire come root senza --user=; si passa da qui solo se l'utente non è root
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        char* argv[] = { (char*)exe, a1, a2, (char*)"--bind-address=127.0.0.1", NULL };
        execv(exe, ini[0] ? argv : (char*[]){ (char*)exe, a2, (char*)"--bind-address=127.0.0.1", NULL });
        _exit(127);
    }
    return pid > 0 ? pid : NOPROC;
#endif
}

static bool proc_alive(Proc pr) {
#ifdef _WIN32
    return WaitForSingleObject(pr, 0) == WAIT_TIMEOUT;
#else
    return waitpid(pr, NULL, WNOHANG) == 0;
#endif
}

// SHUTDOWN già chiesto: si aspetta fino a 30 s, poi si ferma a forza
static void stop_mysqld(Proc pr) {
    for (int i = 0; i < 300 && proc_alive(pr); i++) msleep(100);
#ifdef _WIN32
    if (proc_alive(pr)) TerminateProcess(pr, 1);
    WaitForSingleObject(pr, 5000);
    CloseHandle(pr);
#else
    if (proc_alive(pr)) { kill(pr, SIGKILL); waitpid(pr, NULL, 0); }
#endif
}

bool migrate_pull_databases(const MigPlan* p, int port, const char* user, const char* pw, const char* const* skip, int nskip,
                            const char* dump_path, FILE* report, MigDbStats* st, char* err, size_t en) {
    memset(st, 0, sizeof(*st));
    Mc m = { .fd = BADS };
    Proc pr = NOPROC;
    bool refused, ok = false;
    char exe[1400] = "", ini[1400] = "";
    if (port <= 0) {
        if (!p || !find_mysqld(p, exe, ini, sizeof(exe), &port)) {
            snprintf(err, en, "no MySQL or MariaDB server found in %s", p ? p->root : "?");
            return false;
        }
        REP("server %s (configuration %s, port %d)\n", exe, ini[0] ? ini : "none", port);
    }
    // il vecchio server può essere acceso (si usa), spento o con la porta presa da SegVault (si avvia a parte)
    bool up = mc_connect(&m, "127.0.0.1", port, 600, &refused) && mc_login(&m, user, pw);
    if (up && strstr(m.version, "SegVault") && exe[0]) { mc_close(&m); up = false; refused = true; }
    if (!up && refused && exe[0]) {
        mc_close(&m);
        int fp = free_port();
        pr = fp ? start_mysqld(exe, ini, fp) : NOPROC;
        if (pr == NOPROC) { snprintf(err, en, "cannot start %s", exe); return false; }
        REP("started it on port %d for the copy\n", fp);
        port = fp;
        for (int i = 0; i < 600 && !up && proc_alive(pr); i++) {
            msleep(100);
            up = mc_connect(&m, "127.0.0.1", port, 600, &refused);
            if (up && !mc_login(&m, user, pw)) { up = false; if (!refused) break; }
            if (!up) mc_close(&m);
        }
        if (!up && refused) snprintf(m.err, sizeof(m.err), "it stopped or did not answer in 60 s (see its error log in the data folder)");
    }
    if (!up) { snprintf(err, en, "cannot log in to the MySQL server on port %d as %s: %s", port, user, m.err); goto out; }
    REP("connected to %s\n", m.version);
    FILE* f = fopen(dump_path, "wb");
    if (!f) { snprintf(err, en, "cannot write %s", dump_path); goto out; }
    ok = dump_all(&m, skip, nskip, f, report, st);
    if (fclose(f) != 0) ok = false;
    if (!ok) snprintf(err, en, "copy stopped: %s", m.err[0] ? m.err : "cannot write the dump file");
    REP("users and grants are not copied: create them again in SegVault (Users)\n");
out:
    if (pr != NOPROC) {
        if (m.fd != BADS) mc_query(&m, "SHUTDOWN", NULL, NULL);
        mc_close(&m);
        stop_mysqld(pr);
    }
    mc_close(&m);
    return ok;
}
