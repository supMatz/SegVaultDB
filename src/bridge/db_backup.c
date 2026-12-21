/*
SCOPO: BACKUP / ripristino della cartella dei dati e cartelle che lo statement BACKUP TO non può usare.
       Diviso da db_api.c (CR-M6); tipi e funzioni comuni in db_int.h.
*/
#include "db_int.h"
#include <sys/time.h>

// ── BACKUP / ripristino ─────────────────────────────────────────
// Un backup è una cartella di dati completa (si apre direttamente con segvault o segvault-server):
// dopo un checkpoint si copiano il file delle pagine, il catalogo, la lista delle pagine libere e
// gli utenti; il log resta vuoto. Il lock esclusivo del motore ferma tutto durante la copia.
static const char* const BK_FILES[5] = { "segvault.db", "segvault.cat", "segvault.free", "users.dat", "sequences.txt" };

static bool bk_copy(const char* from, const char* to, bool must_exist, char* err, size_t errn) {
    int in = sv_open(from, SV_O_RDONLY, 0);
    if (in < 0) {
        if (!must_exist) { remove(to); return true; }
        snprintf(err, errn, "cannot read %.400s", from);
        return false;
    }
    int out = sv_open(to, SV_O_WRONLY | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (out < 0) { sv_close(in); snprintf(err, errn, "cannot write %.400s", to); return false; }
    char* buf = sv_malloc(1 << 20);
    bool ok = buf != NULL;
    while (ok) {
        int n = (int)sv_read(in, buf, 1u << 20);
        if (n < 0) ok = false;
        if (n <= 0) break;
        ok = sv_write_full(out, buf, (size_t)n);
    }
    if (ok) ok = sv_fsync(out) == 0;
    free(buf);
    sv_close(in);
    if (sv_close(out) != 0) ok = false;
    if (!ok) snprintf(err, errn, "copy to %.400s failed", to);
    return ok;
}

static bool bk_has_data(const char* dir) {
    char p[700];
    snprintf(p, sizeof(p), "%.600s" SV_PATH_SEP "segvault.db", dir);
    int fd = sv_open(p, SV_O_RDONLY, 0);
    if (fd < 0) return false;
    sv_close(fd);
    return true;
}

static bool bk_copy_dir(const char* from, const char* to, char* err, size_t errn) {
    for (int i = 0; i < 5; i++) {
        char a[700], b[700];
        snprintf(a, sizeof(a), "%.600s" SV_PATH_SEP "%s", from, BK_FILES[i]);
        snprintf(b, sizeof(b), "%.600s" SV_PATH_SEP "%s", to, BK_FILES[i]);
        if (!bk_copy(a, b, i < 2, err, errn)) return false;
    }
    char w[700];
    snprintf(w, sizeof(w), "%.600s" SV_PATH_SEP "segvault.wal", to);
    remove(w);                                            // log vuoto: niente da rifare
    return true;
}

bool db_backup_impl(const char* dir, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (!dir || !dir[0]) { snprintf(err, errn, "Missing backup folder"); return false; }
    if (g_open_tx > 0) { snprintf(err, errn, "BACKUP is not allowed while a transaction is open"); return false; }
    if (!strcmp(dir, g_db.data_dir)) { snprintf(err, errn, "The backup folder must not be the data folder"); return false; }
    char part[600];                                      // crea anche le cartelle intermedie
    sv_strlcpy(part, sizeof(part), dir);
    for (char* q = part + 1; *q; q++)
        if (*q == '/' || *q == '\\') { char c = *q; *q = '\0'; sv_mkdir(part); *q = c; }
    sv_mkdir(dir);                                        // può esistere già
    if (bk_has_data(dir)) { snprintf(err, errn, "%.300s already contains a database: choose an empty folder", dir); return false; }
    if (!do_checkpoint()) { snprintf(err, errn, "Checkpoint failed"); return false; }
    free_list_save();
    sv_fsync(g_db.db_fd);
    if (!bk_copy_dir(g_db.data_dir, dir, err, errn)) return false;
    // P4.4: da dove riparte il log dopo questo backup e quando: il ripristino a un istante rifà l'archivio da qui
    char w[700];
    snprintf(w, sizeof(w), "%.600s" SV_PATH_SEP "wal-start.lsn", dir);
    FILE* f = fopen(w, "w");
    if (!f || fprintf(f, "%lld %lld\n", (long long)wal_size(g_db.wal), (long long)db_now_us()) < 0) {
        if (f) fclose(f);
        snprintf(err, errn, "cannot write %.400s", w);
        return false;
    }
    if (fclose(f) != 0) { snprintf(err, errn, "cannot write %.400s", w); return false; }
    return true;
}

bool db_init_impl(const char* data_directory);

// ── archivio del log e ripristino a un istante (P4.4) ──────────────
// SET GLOBAL wal_archive = ON crea <dati>/wal-archive con il file max_mb (limite dell'archivio in MB): da lì
// ogni log svuotato o eliminato viene copiato nell'archivio (wal.c: archive_log). Un backup fatto con l'archivio
// acceso più i segmenti archiviati dopo permettono di ricostruire i dati a un istante qualsiasi successivo.
int64_t db_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

static void arch_path(const char* data_dir, char* out, size_t n) {
    snprintf(out, n, "%.560s" SV_PATH_SEP "wal-archive", data_dir);
}

void db_wal_archive_load(const char* data_dir) {
    char d[600], m[640];
    arch_path(data_dir, d, sizeof(d));
    snprintf(m, sizeof(m), "%s" SV_PATH_SEP "max_mb", d);
    FILE* f = fopen(m, "r");
    long long mb = 0;
    if (f) {
        if (fscanf(f, "%lld", &mb) != 1 || mb <= 0) mb = 1024;
        fclose(f);
        wal_set_archive(d, (int64_t)mb << 20);
    } else wal_set_archive(NULL, 0);
}

static bool arch_enable(const char* data_dir, long long mb) {
    char d[600], m[640];
    arch_path(data_dir, d, sizeof(d));
    sv_mkdir(d);
    snprintf(m, sizeof(m), "%s" SV_PATH_SEP "max_mb", d);
    FILE* f = fopen(m, "w");
    if (!f) return false;
    bool ok = fprintf(f, "%lld\n", mb) > 0;
    if (fclose(f) != 0) ok = false;
    if (ok) wal_set_archive(d, (int64_t)mb << 20);
    return ok;
}

// SET GLOBAL wal_archive_max_mb: il limite dell'archivio acceso (riscritto in max_mb), o di quello che si accenderà
static long long g_arch_mb = 1024;

bool db_wal_archive_set_mb(long long mb, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (mb < 1 || mb > (1LL << 24)) { snprintf(err, errn, "wal_archive_max_mb is a number of megabytes (1 to 16777216)"); return false; }
    if (wal_archive_dir() && !arch_enable(g_db.data_dir, mb)) { snprintf(err, errn, "cannot write the WAL archive limit"); return false; }
    g_arch_mb = mb;
    return true;
}

bool db_wal_archive_on(void) { return wal_archive_dir() != NULL; }

long long db_wal_archive_mb(void) {
    int64_t m = wal_archive_max();
    return m > 0 ? (long long)(m >> 20) : g_arch_mb;
}

bool db_wal_archive_set(bool on, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (on) {
        if (wal_archive_dir()) return true;
        if (!arch_enable(g_db.data_dir, g_arch_mb)) { snprintf(err, errn, "cannot create the WAL archive folder"); return false; }
        return true;
    }
    char d[600], m[640];
    arch_path(g_db.data_dir, d, sizeof(d));
    snprintf(m, sizeof(m), "%s" SV_PATH_SEP "max_mb", d);
    remove(m);                                            // i segmenti restano: li toglie chi vuole
    wal_set_archive(NULL, 0);
    return true;
}

bool db_log_bin_on(void) { return bl_enabled(); }
const char* db_server_uuid(void) { return bl_server_uuid(); }

bool db_log_bin_set(bool on, char* err, size_t errn) {   // P4.4 fase 3: SET GLOBAL log_bin
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    return bl_set_enabled(on, err, errn);
}

// l'archivio attuale va in <keep>/wal-archive-<istante> (dopo un ripristino gli LSN ricominciano da quelli del
// backup: i segmenti vecchi si confonderebbero con i nuovi); se era acceso se ne apre uno nuovo, vuoto
static void arch_set_aside(const char* data_dir, const char* keep) {
    char d[600], m[640], to[700];
    arch_path(data_dir, d, sizeof(d));
    snprintf(m, sizeof(m), "%s" SV_PATH_SEP "max_mb", d);
    long long mb = 0;
    FILE* f = fopen(m, "r");
    if (f) {
        if (fscanf(f, "%lld", &mb) != 1 || mb <= 0) mb = 1024;
        fclose(f);
    }
    wal_set_archive(NULL, 0);
    snprintf(to, sizeof(to), "%.600s" SV_PATH_SEP "wal-archive-%lld", keep, (long long)db_now_us());
    if (rename(d, to) != 0 && errno != ENOENT)
        fprintf(stderr, "[SegVault] cannot move the WAL archive %s aside\n", d);
    if (mb > 0) arch_enable(data_dir, mb);
}

// 'YYYY-MM-DD HH:MM:SS[.ffffff]' (ora locale) -> microsecondi UTC
static bool parse_when(const char* s, int64_t* us) {
    int Y, M, D, h, mi, sec, n = 0;
    if (!s || sscanf(s, "%d-%d-%d %d:%d:%d%n", &Y, &M, &D, &h, &mi, &sec, &n) != 6) return false;
    int64_t frac = 0;
    const char* p = s + n;
    if (*p == '.') {
        int digits = 0;
        for (p++; *p >= '0' && *p <= '9'; p++)
            if (digits < 6) { frac = frac * 10 + (*p - '0'); digits++; }
        if (!digits) return false;
        while (digits++ < 6) frac *= 10;
    }
    while (*p == ' ') p++;
    if (*p || M < 1 || M > 12 || D < 1 || D > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60) return false;
    struct tm tm = {0};
    tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = sec; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return false;
    *us = (int64_t)t * 1000000 + frac;
    return true;
}

// PURGE {BINARY|MASTER} LOGS TO 'file' | BEFORE espr, RESET MASTER (P4.31)
QueryResult* exec_purge_logs(const ASTNode* stmt) {
    char err[300] = "";
    if (stmt->purge.reset) return bl_reset(err, sizeof(err)) ? result_ok(0) : result_error(err);
    if (stmt->purge.to[0]) return bl_purge(stmt->purge.to, 0, err, sizeof(err)) ? result_ok(0) : result_error(err);
    g_db.exec_ctx.priv_off++;                         // espressione dell'utente, i permessi sono già di un admin
    QueryResult* r = executor_run(&g_db.exec_ctx, (ASTNode*)stmt->purge.before);
    g_db.exec_ctx.priv_off--;
    int64_t us = 0;
    bool ok = r && r->success && r->num_rows == 1 && r->num_cols == 1 && !r->rows[0].cells[0].is_null
              && parse_when(r->rows[0].cells[0].value, &us);
    if (!ok) snprintf(err, sizeof(err), "%.250s", r && !r->success ? r->error : "Incorrect DATETIME value in PURGE ... BEFORE");
    db_result_free(r);
    if (!ok) return result_error(err);
    return bl_purge(NULL, us, err, sizeof(err)) ? result_ok(0) : result_error(err);
}

// alberi degli indici su disco via dal catalogo (le loro pagine non sono nel log: dopo il ripristino potrebbero
// contenere altro). Le pagine restano occupate finché VACUUM non le recupera
static bool cat_drop_trees(const char* cat_path) {
    Catalog* c = catalog_load(cat_path);
    if (!c) return false;
    for (int d = 0; d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++) {
            TableSchema* ts = c->databases[d].tables[t];
            ts->ntrees = 0;
            ts->tail_page = ts->tail_root = 0;
        }
    bool ok = catalog_save(c, cat_path) == SV_OK;
    catalog_free(c);
    return ok;
}

// i dati come erano all'istante when: backup in dir (fatto con l'archivio acceso), poi i record dell'archivio
// fino all'ultimo COMMIT / DDL non successivo a when; le transazioni ancora aperte a quel punto si annullano.
// Utenti e sequenze restano quelli attuali; i dati di prima vanno in <dati>/before-restore
bool db_restore_at_impl(const char* dir, const char* when, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (g_open_tx > 0) { snprintf(err, errn, "Restore is not allowed while a transaction is open"); return false; }
    if (!dir || !bk_has_data(dir)) { snprintf(err, errn, "%.300s is not a SegVault backup (segvault.db missing)", dir ? dir : ""); return false; }
    if (!strcmp(dir, g_db.data_dir)) { snprintf(err, errn, "That is the data folder itself"); return false; }
    int64_t until = 0;
    if (!parse_when(when, &until)) { snprintf(err, errn, "Invalid point in time '%.100s' (use 'YYYY-MM-DD HH:MM:SS')", when ? when : ""); return false; }
    char sp[700];
    snprintf(sp, sizeof(sp), "%.600s" SV_PATH_SEP "wal-start.lsn", dir);
    FILE* f = fopen(sp, "r");
    long long from = 0, taken = 0;
    bool have = f && fscanf(f, "%lld %lld", &from, &taken) == 2 && from > 0;
    if (f) fclose(f);
    if (!have) { snprintf(err, errn, "%.300s has no wal-start.lsn: it was not made by BACKUP of this version", dir); return false; }
    if (until < taken) { snprintf(err, errn, "The point in time is before the backup was taken"); return false; }
    char ad[600];
    arch_path(g_db.data_dir, ad, sizeof(ad));
    if (!do_checkpoint()) { snprintf(err, errn, "Checkpoint failed"); return false; }   // il log attuale va nell'archivio
    free_list_save();
    sv_fsync(g_db.db_fd);
    char dd[512], keep[600], pitr[700];
    sv_strlcpy(dd, sizeof(dd), g_db.data_dir);
    snprintf(keep, sizeof(keep), "%.560s" SV_PATH_SEP "before-restore", dd);
    snprintf(pitr, sizeof(pitr), "%.600s" SV_PATH_SEP "segvault.wal.pitr", dd);
    if (wal_archive_build(ad, (int64_t)from, until, pitr, err, errn) != SV_OK) return false;
    sv_mkdir(keep);
    if (!bk_copy_dir(dd, keep, err, errn)) { remove(pitr); return false; }
    db_shutdown_impl();
    wal_set_archive(NULL, 0);                             // il recupero qui sotto non archivia il log rifatto
    bool ok = true;
    char db_p[700], cat_p[700], log_p[700];
    snprintf(db_p, sizeof(db_p), "%s" SV_PATH_SEP "segvault.db", dd);
    snprintf(cat_p, sizeof(cat_p), "%s" SV_PATH_SEP "segvault.cat", dd);
    snprintf(log_p, sizeof(log_p), "%s" SV_PATH_SEP "segvault.wal", dd);
    for (int i = 0; ok && i < 3; i++) {                   // pagine, catalogo, pagine libere (utenti e sequenze no)
        char a[700], b[700];
        snprintf(a, sizeof(a), "%.600s" SV_PATH_SEP "%s", dir, BK_FILES[i]);
        snprintf(b, sizeof(b), "%.600s" SV_PATH_SEP "%s", dd, BK_FILES[i]);
        ok = bk_copy(a, b, i < 2, err, errn);
    }
    if (ok) ok = cat_drop_trees(cat_p);                   // anche prima: una caduta durante il recupero lo rifà
    if (ok && sv_replace_file(pitr, log_p) != 0) { ok = false; snprintf(err, errn, "cannot put the rebuilt transaction log in place"); }
    if (ok) {
        char rerr[400] = "";
        int rrc = wal_recovery(log_p, db_p, cat_p, rerr, sizeof(rerr));
        wal_recovery_trees_free();                        // alberi già tolti dal catalogo: nulla da riprendere
        if (rrc != SV_OK) {
            ok = false;
            snprintf(err, errn, "recovery of the rebuilt log failed: %.300s", rerr[0] ? rerr : "I/O error");
        }
    }
    if (ok) {                                             // il prossimo log riparte oltre gli LSN rifatti
        int fd = sv_open(db_p, SV_O_RDWR, 0);
        uint64_t hl = 1;
        if (fd >= 0) page_header_read(fd, &hl);
        uint64_t end = (uint64_t)wal_recovery_end_lsn();
        ok = fd >= 0 && (end <= hl || page_header_write(fd, end) == SV_OK) && sv_fsync(fd) == 0;
        if (fd >= 0) sv_close(fd);
        if (ok) ok = cat_drop_trees(cat_p);
        if (!ok) snprintf(err, errn, "cannot finish the point-in-time restore");
    }
    if (ok) arch_set_aside(dd, keep);
    if (!ok) {                                            // rimette i dati di prima
        char e2[300];
        remove(log_p);
        remove(pitr);
        bk_copy_dir(keep, dd, e2, sizeof(e2));
    }
    db_wal_archive_load(dd);
    if (!db_init_impl(dd)) {
        snprintf(err, errn, "Restored files cannot be opened: %.200s (previous data in %.200s)", g_init_error, keep);
        return false;
    }
    return ok;
}

bool db_restore_impl(const char* dir, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (g_open_tx > 0) { snprintf(err, errn, "Restore is not allowed while a transaction is open"); return false; }
    if (!dir || !bk_has_data(dir)) { snprintf(err, errn, "%.300s is not a SegVault backup (segvault.db missing)", dir ? dir : ""); return false; }
    if (!strcmp(dir, g_db.data_dir)) { snprintf(err, errn, "That is the data folder itself"); return false; }
    // i dati attuali restano in <dati>/before-restore: un ripristino sbagliato si può annullare
    char keep[600];
    snprintf(keep, sizeof(keep), "%.560s" SV_PATH_SEP "before-restore", g_db.data_dir);
    sv_mkdir(keep);
    char dd[512];
    sv_strlcpy(dd, sizeof(dd), g_db.data_dir);
    if (!do_checkpoint()) { snprintf(err, errn, "Checkpoint failed"); return false; }
    free_list_save();
    sv_fsync(g_db.db_fd);
    if (!bk_copy_dir(dd, keep, err, errn)) return false;
    db_shutdown_impl();
    arch_set_aside(dd, keep);                             // l'archivio del log è di un'altra storia
    bool ok = bk_copy_dir(dir, dd, err, errn);
    if (!ok) {                                            // rimette i dati di prima
        char e2[300];
        bk_copy_dir(keep, dd, e2, sizeof(e2));
    }
    if (!db_init_impl(dd)) { snprintf(err, errn, "Restored files cannot be opened: %.200s (previous data in %.200s)", g_init_error, keep); return false; }
    return ok;
}

// ── cartelle che lo statement SQL BACKUP TO non può usare (CR-B6) ──
// Il server registra la sua cartella web e quelle dei siti: un backup lì dentro metterebbe database e users.dat
// nella radice di un sito. Il backup dalla GUI (db_backup) non passa di qui: il percorso lo sceglie l'utente.
static SvRwLock g_bk_deny_lock = SV_RWLOCK_INIT;
static char**   g_bk_deny;
static int      g_bk_deny_n;

// percorso assoluto con i link risolti, anche se le ultime cartelle non esistono ancora (".." vietato dopo di esse)
static bool bk_existing(const char* p, char* abs, size_t absn) {
#ifdef _WIN32
    struct _stat64 st;
    char probe[8];
    if (strlen(p) == 2 && p[1] == ':') { snprintf(probe, sizeof(probe), "%s/", p); p = probe; }   // "C:" = radice del disco
    if (_stat64(p, &st) != 0 || !_fullpath(abs, p, absn)) return false;
    for (char* q = abs; *q; q++) if (*q == '\\') *q = '/';
    return true;
#else
    char tmp[PATH_MAX];
    if (!realpath(p, tmp) || strlen(tmp) >= absn) return false;
    memcpy(abs, tmp, strlen(tmp) + 1);
    return true;
#endif
}

static bool bk_resolve(const char* path, char* out, size_t outn) {
    char tmp[4096];
    int n;
    bool absolute = path[0] == '/' || path[0] == '\\' || (isalpha((unsigned char)path[0]) && path[1] == ':');
    if (absolute) n = snprintf(tmp, sizeof(tmp), "%s", path);
    else {
        char cwd[2048];
        if (!getcwd(cwd, sizeof(cwd))) return false;
        n = snprintf(tmp, sizeof(tmp), "%s/%s", cwd, path);
    }
    if (n < 0 || n >= (int)sizeof(tmp)) return false;
    for (char* q = tmp; *q; q++) if (*q == '\\') *q = '/';
    size_t cut = strlen(tmp);
    while (cut > 1 && tmp[cut - 1] == '/') tmp[--cut] = '\0';
    for (;;) {                                           // tmp[0, cut) = cartella che forse esiste, il resto è nuovo
        char abs[4096];
        char save = tmp[cut];
        tmp[cut] = '\0';
        bool ok = bk_existing(cut ? tmp : "/", abs, sizeof(abs));
        tmp[cut] = save;
        if (ok) {
            const char* rest = tmp + cut;                 // "" oppure "/a/b"
            for (const char* c = rest; *c; ) {            // ".." nella parte nuova non si potrebbe risolvere
                c++;
                const char* e = strchr(c, '/');
                size_t cl = e ? (size_t)(e - c) : strlen(c);
                if (cl == 2 && c[0] == '.' && c[1] == '.') return false;
                c += cl;
            }
            size_t al = strlen(abs);
            while (al > 0 && abs[al - 1] == '/') abs[--al] = '\0';   // "/" -> "", "C:/" -> "C:"
            n = snprintf(out, outn, "%s%s", abs, rest);
            if (!out[0] && outn > 1) { out[0] = '/'; out[1] = '\0'; }
            return n >= 0 && n < (int)outn;
        }
        if (cut == 0) return false;
        size_t k = cut;
        while (k > 0 && tmp[k - 1] != '/') k--;
        if (k == 0) return false;
        cut = k - 1;
    }
}

static bool bk_under(const char* p, const char* root) {   // p è root o una sua sottocartella
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') rl--;
#ifdef _WIN32
    if (strncasecmp(p, root, rl)) return false;
#else
    if (strncmp(p, root, rl)) return false;
#endif
    return p[rl] == '\0' || p[rl] == '/' || (rl == 1 && root[0] == '/');
}

void db_backup_protect(const char* dir, bool on) {
    char abs[4096];
    if (!dir || !dir[0] || !bk_resolve(dir, abs, sizeof(abs))) return;
    sv_rw_wr(&g_bk_deny_lock);
    if (on) {
        char** nv = realloc(g_bk_deny, sizeof(char*) * (size_t)(g_bk_deny_n + 1));
        char* d = nv ? strdup(abs) : NULL;
        if (nv) g_bk_deny = nv;
        if (d) g_bk_deny[g_bk_deny_n++] = d;
    } else {
        for (int i = 0; i < g_bk_deny_n; i++)
            if (!strcmp(g_bk_deny[i], abs)) { free(g_bk_deny[i]); g_bk_deny[i] = g_bk_deny[--g_bk_deny_n]; break; }
    }
    sv_rw_wrunlock(&g_bk_deny_lock);
}

bool backup_target_ok(const char* dir, char* err, size_t errn) {
    char abs[4096], data[4096];
    if (!dir || !dir[0]) { snprintf(err, errn, "Missing backup folder"); return false; }
    if (!bk_resolve(dir, abs, sizeof(abs))) { snprintf(err, errn, "Invalid backup folder: %.300s", dir); return false; }
    if (bk_resolve(g_db.data_dir, data, sizeof(data)) && bk_under(abs, data)) {
        snprintf(err, errn, "The backup folder must not be inside the data folder");
        return false;
    }
    bool deny = false;
    sv_rw_rd(&g_bk_deny_lock);
    for (int i = 0; i < g_bk_deny_n && !deny; i++) deny = bk_under(abs, g_bk_deny[i]);
    sv_rw_rdunlock(&g_bk_deny_lock);
    if (deny) { snprintf(err, errn, "The backup folder must not be inside a folder served by the web server"); return false; }
    return true;
}

bool db_backup(const char* dir, char* err, size_t errn) {
    db_lock();
    bool r = db_backup_impl(dir, err, errn);
    db_unlock();
    return r;
}

bool db_restore(const char* dir, char* err, size_t errn) {
    db_lock();
    UNSAFE_BUMP();
    bool r = db_restore_impl(dir, err, errn);
    db_unlock();
    return r;
}

bool db_restore_at(const char* dir, const char* when, char* err, size_t errn) {
    db_lock();
    UNSAFE_BUMP();
    bool r = db_restore_at_impl(dir, when, err, errn);
    db_unlock();
    return r;
}



// PD2: verifica di un backup senza toccarlo: copia in una cartella temporanea, apertura del motore (che rifà i
// controlli dell'avvio) e CHECK TABLE di ogni tabella. Il motore non deve essere aperto. Ritorna i problemi trovati,
// -1 se il backup non si apre; ogni riga del risultato va su out
int db_verify_backup(const char* dir, FILE* out, char* err, size_t errn) {
    if (g_db.initialized) { snprintf(err, errn, "The engine is already open"); return -1; }
    if (!dir || !bk_has_data(dir)) { snprintf(err, errn, "%.300s is not a SegVault backup (segvault.db missing)", dir ? dir : ""); return -1; }
    const char* td = getenv("TMPDIR");
    if (!td || !td[0]) td = getenv("TEMP");
    if (!td || !td[0]) td = "/tmp";
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%.500s" SV_PATH_SEP "segvault-verify-%lld", td, (long long)db_now_us());
    if (sv_mkdir(tmp) != 0) { snprintf(err, errn, "cannot create %.500s", tmp); return -1; }
    int problems = -1;
    if (!bk_copy_dir(dir, tmp, err, errn)) goto done;
    if (!db_init(tmp)) { snprintf(err, errn, "The backup cannot be opened: %.400s", g_init_error); goto done; }
    problems = 0;
    Catalog* cat = engine_state_default()->catalog;
    for (int d = 0; d < cat->num_databases; d++)
        for (int t = 0; t < cat->databases[d].num_tables; t++) {
            char q[3 * SV_MAX_NAME_LEN + 40];
            snprintf(q, sizeof(q), "USE `%s`", cat->databases[d].name);
            db_result_free(db_execute(q));
            snprintf(q, sizeof(q), "CHECK TABLE `%s`", cat->databases[d].tables[t]->name);
            QueryResult* r = db_execute(q);
            if (!r || !r->success) {
                fprintf(out, "%s.%s: error: %s\n", cat->databases[d].name, cat->databases[d].tables[t]->name, r ? r->error : "out of memory");
                problems++;
            } else for (int i = 0; i < r->num_rows; i++) {
                const char* type = r->rows[i].cells[2].value ? r->rows[i].cells[2].value : "";
                fprintf(out, "%s.%s: %s: %s\n", cat->databases[d].name, r->rows[i].cells[0].value, type,
                        r->rows[i].cells[3].value ? r->rows[i].cells[3].value : "");
                if (!strcasecmp(type, "error")) problems++;
            }
            db_result_free(r);
        }
    db_shutdown();
done:
    for (int i = 0; i < 7; i++) {
        static const char* const LEFT[2] = { "segvault.wal", "auto.cnf" };
        char p[700];
        snprintf(p, sizeof(p), "%s" SV_PATH_SEP "%s", tmp, i < 5 ? BK_FILES[i] : LEFT[i - 5]);
        remove(p);
    }
#ifdef _WIN32
    int rm = _rmdir(tmp);
#else
    int rm = rmdir(tmp);
#endif
    if (rm != 0) fprintf(out, "warning: %s not removed\n", tmp);
    return problems;
}
