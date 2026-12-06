/*
SCOPO: BACKUP / ripristino della cartella dei dati e cartelle che lo statement BACKUP TO non può usare.
       Diviso da db_api.c (CR-M6); tipi e funzioni comuni in db_int.h.
*/
#include "db_int.h"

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
    return bk_copy_dir(g_db.data_dir, dir, err, errn);
}

bool db_init_impl(const char* data_directory);

static bool db_restore_impl(const char* dir, char* err, size_t errn) {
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


