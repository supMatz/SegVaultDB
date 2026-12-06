/*
SCOPO: i siti del server per il pannello della GUI (vedi sites.h).
*/
#include "sites.h"
#include "../bridge/db_api.h"
#include "../platform_compat.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

#define INI_MAX (1 << 20)

static bool is_dir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static bool is_file(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
static bool make_dir(const char* p) {
#ifdef _WIN32
    return _mkdir(p) == 0;
#else
    return mkdir(p, 0755) == 0;                          // cartelle di siti web: leggibili dal server e dall'utente
#endif
}

// cartella e intermedie (come mkdir -p); *made = la prima creata ("" se c'era già tutto), per l'annullamento
static bool make_dirs(const char* path, char* made, size_t mn) {
    if (made && mn) made[0] = '\0';
    char p[1100];
    snprintf(p, sizeof(p), "%s", path);
    for (char* q = p + 1; ; q++) {
        if (*q == '/' || *q == '\\' || !*q) {
            char c = *q;
            *q = '\0';
            if (!is_dir(p)) {
                if (!make_dir(p)) return false;
                if (made && mn && !made[0]) snprintf(made, mn, "%s", p);
            }
            *q = c;
            if (!c) break;
        }
    }
    return true;
}

// tutto il file in memoria (terminato da '\0'); NULL se manca o è oltre 1 MB
static char* read_all(const char* path) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    char* buf = malloc(INI_MAX + 1);
    size_t n = buf ? fread(buf, 1, INI_MAX + 1, f) : 0;
    fclose(f);
    if (!buf || n > INI_MAX) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}

// private = solo il proprietario (0600 / ACL del proprietario): per il .env con la password del database
static bool write_file(const char* path, const char* text, bool private_file) {
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = private_file ? sv_fopen_private(tmp, "wb") : fopen(tmp, "wb" SV_FE);
    if (!f) return false;
    bool ok = fputs(text, f) >= 0;
    if (!ok) { fclose(f); remove(tmp); return false; }
    return sv_fclose_replace(f, tmp, path);
}
static bool write_new(const char* path, const char* text) { return write_file(path, text, false); }

// valore della chiave key in un testo KEY=VALUE (righe con \n o \r\n); false se non c'è
static bool kv_get(const char* text, const char* key, char* out, size_t on) {
    size_t kl = strlen(key);
    for (const char* l = text; l && *l; ) {
        const char* nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl - l) : strlen(l);
        if (len && l[len - 1] == '\r') len--;
        if (len > kl && !strncmp(l, key, kl) && l[kl] == '=') {
            snprintf(out, on, "%.*s", (int)(len - kl - 1), l + kl + 1);
            return true;
        }
        l = nl ? nl + 1 : NULL;
    }
    return false;
}

bool ini_set_keys(const char* path, const char* const* keys, const char* const* values, int n, char* err, size_t en) {
    char* old = NULL;
    if (is_file(path) && !(old = read_all(path))) { snprintf(err, en, "cannot read %s", path); return false; }
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) { free(old); snprintf(err, en, "cannot write %s", path); return false; }
    bool* done = calloc((size_t)(n ? n : 1), sizeof(bool));
    if (!done) { fclose(f); remove(tmp); free(old); snprintf(err, en, "out of memory"); return false; }
    bool crlf = old && strstr(old, "\r\n");
    for (const char* l = old; l && *l; ) {
        const char* nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl + 1 - l) : strlen(l);   // con il suo a capo
        int hit = -1;
        for (int i = 0; i < n && hit < 0; i++) {
            size_t kl = strlen(keys[i]);
            if (len > kl && !strncmp(l, keys[i], kl) && l[kl] == '=') hit = i;
        }
        if (hit < 0) fwrite(l, 1, len, f);
        else if (values[hit] && !done[hit]) { fprintf(f, "%s=%s%s", keys[hit], values[hit], crlf ? "\r\n" : "\n"); done[hit] = true; }
        else done[hit] = true;                            // tolta (o doppione)
        l = nl ? nl + 1 : NULL;
    }
    if (old && *old && old[strlen(old) - 1] != '\n') fputs(crlf ? "\r\n" : "\n", f);   // l'ultima riga senza a capo
    for (int i = 0; i < n; i++)
        if (!done[i] && values[i]) fprintf(f, "%s=%s%s", keys[i], values[i], crlf ? "\r\n" : "\n");
    free(done);
    free(old);
    if (!sv_fclose_replace(f, tmp, path)) { snprintf(err, en, "cannot write %s", path); return false; }
    return true;
}

// ── elenco ──

static bool label_ok(const char* s) {                    // regole del server per le cartelle (site_label, web.c)
    size_t n = strlen(s);
    if (n == 0 || n > 63) return false;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_') return false;
    return true;
}

bool site_name_ok(const char* s) {
    size_t n = s ? strlen(s) : 0;
    if (n == 0 || n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (size_t i = 0; i < n; i++) if (!islower((unsigned char)s[i]) && !isdigit((unsigned char)s[i]) && s[i] != '-') return false;
    return true;
}

// .php-version e .env della cartella (o di quella sopra public/)
static void folder_details(SiteInfo* s) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/public", s->target);
    s->has_public = is_dir(p);
    snprintf(p, sizeof(p), "%s/.php-version", s->target);
    char* t = read_all(p);
    if (t) {
        size_t k = strcspn(t, " \t\r\n");
        if (k && k < sizeof(s->php) && !s->php[0]) { memcpy(s->php, t, k); s->php[k] = '\0'; s->php_from = PHP_FROM_FILE; }
        free(t);
    }
    snprintf(p, sizeof(p), "%s/.env", s->target);
    if ((t = read_all(p))) {
        s->has_env = true;
        kv_get(t, "DB_DATABASE", s->db, sizeof(s->db));
        free(t);
    }
}

static int name_cmp(const void* a, const void* b) { return strcasecmp(((const SiteInfo*)a)->name, ((const SiteInfo*)b)->name); }

static bool push(SiteInfo** v, int* n, int* cap) {
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 16;
        SiteInfo* nv = realloc(*v, sizeof(SiteInfo) * (size_t)nc);
        if (!nv) return false;
        *v = nv;
        *cap = nc;
    }
    memset(&(*v)[*n], 0, sizeof(SiteInfo));
    (*n)++;
    return true;
}

static int find_name(const SiteInfo* v, int n, const char* name) {
    for (int i = 0; i < n; i++) if (!strcasecmp(v[i].name, name)) return i;
    return -1;
}

int sites_list(const char* web_dir, const char* ini_path, SiteInfo** out) {
    SiteInfo* v = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    // righe di server.ini (prima: vincono sulle cartelle con lo stesso nome, come nel server)
    char* ini = ini_path ? read_all(ini_path) : NULL;
    for (const char* l = ini; l && *l; ) {
        const char* nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl - l) : strlen(l);
        if (len && l[len - 1] == '\r') len--;
        const char* eq = memchr(l, '=', len);
        if (len > 5 && !strncmp(l, "site.", 5) && eq && eq > l + 5 && (size_t)(eq - l - 5) < sizeof(v[0].name)) {
            if (!push(&v, &n, &cap)) { free(ini); free(v); return -1; }
            SiteInfo* s = &v[n - 1];
            snprintf(s->name, sizeof(s->name), "%.*s", (int)(eq - l - 5), l + 5);
            snprintf(s->target, sizeof(s->target), "%.*s", (int)(len - (size_t)(eq + 1 - l)), eq + 1);
            s->kind = !strncmp(s->target, "http://", 7) || !strncmp(s->target, "https://", 8) || strspn(s->target, "0123456789") == strlen(s->target)
                      ? SITE_PROXY : SITE_NAMED_FOLDER;
        }
        l = nl ? nl + 1 : NULL;
    }
    for (int i = 0; ini && i < n; i++) {
        char key[96];
        snprintf(key, sizeof(key), "site_php.%s", v[i].name);
        if (kv_get(ini, key, v[i].php, sizeof(v[i].php)) && v[i].php[0]) v[i].php_from = PHP_FROM_INI;
        snprintf(key, sizeof(key), "site_proc.%s", v[i].name);
        kv_get(ini, key, v[i].proc, sizeof(v[i].proc));
    }
    free(ini);
    for (int i = 0; i < n; i++) if (v[i].kind == SITE_NAMED_FOLDER) folder_details(&v[i]);
    // sottocartelle della cartella web
    DIR* d = web_dir && web_dir[0] ? opendir(web_dir) : NULL;
    struct dirent* e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !label_ok(e->d_name) || find_name(v, n, e->d_name) >= 0) continue;
        char p[1200];
        snprintf(p, sizeof(p), "%s/%s", web_dir, e->d_name);
        if (!is_dir(p) || strlen(p) >= sizeof(v[0].target)) continue;   // (un percorso troncato sarebbe un altro)
        if (!push(&v, &n, &cap)) { closedir(d); free(v); return -1; }
        SiteInfo* s = &v[n - 1];
        snprintf(s->name, sizeof(s->name), "%s", e->d_name);
        memcpy(s->target, p, strlen(p) + 1);
        s->kind = SITE_FOLDER;
        folder_details(s);
    }
    if (d) closedir(d);
    if (n) qsort(v, (size_t)n, sizeof(SiteInfo), name_cmp);
    *out = v;
    return n;
}

void sites_free(SiteInfo* v) { free(v); }

// ── creazione ──

static const char* STATIC_PAGE =
    "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n<title>%s</title>\n"
    "<style>body{font-family:system-ui,sans-serif;margin:0;display:grid;place-items:center;height:100vh;background:#0f172a;color:#e2e8f0}"
    "main{text-align:center}h1{font-size:2.5rem;margin:0 0 .5rem}p{color:#94a3b8}</style>\n</head>\n<body>\n<main>\n"
    "<h1>%s</h1>\n<p>Edit index.html in the site folder to change this page.</p>\n</main>\n</body>\n</html>\n";

static const char* PHP_PAGE =
    "<?php\n// %s: pagina iniziale creata da SegVault. Le credenziali del database, se c'è, sono nel file .env\n"
    "$env = is_file(__DIR__ . '/.env') ? parse_ini_file(__DIR__ . '/.env', false, INI_SCANNER_RAW) : [];\n"
    "$db = 'no database';\n"
    "if (!empty($env['DB_DATABASE'])) {\n"
    "    try {\n"
    "        $pdo = new PDO(\"mysql:host={$env['DB_HOST']};port={$env['DB_PORT']};dbname={$env['DB_DATABASE']}\", $env['DB_USERNAME'], $env['DB_PASSWORD']);\n"
    "        $db = 'connected to ' . htmlspecialchars($env['DB_DATABASE']);\n"
    "    } catch (Throwable $e) { $db = 'database error: ' . htmlspecialchars($e->getMessage()); }\n"
    "}\n?>\n<!doctype html>\n<html lang=\"en\">\n<head><meta charset=\"utf-8\"><title>%s</title>\n"
    "<style>body{font-family:system-ui,sans-serif;margin:3rem;background:#0f172a;color:#e2e8f0}code{color:#7dd3fc}</style></head>\n"
    "<body>\n<h1>%s</h1>\n<p>PHP <code><?= PHP_VERSION ?></code> &middot; <?= $db ?></p>\n"
    "<p>Edit index.php in the site folder to start.</p>\n</body>\n</html>\n";

typedef struct {                                          // cosa annullare se un passo fallisce
    char dir[1100];                                       // cartella creata (la prima di quelle create)
    char files[4][1200];
    int  nfiles;
    char ini_keys[3][96];
    int  nkeys;
    char db[64];
    char user[64];
    const char* ini_path;
} Undo;

static void undo_all(Undo* u) {
    if (u->user[0]) db_user_drop(u->user, NULL, 0);
    if (u->db[0]) db_drop_database(u->db, NULL, 0);
    if (u->nkeys) {
        const char* k[3]; const char* nv[3] = { NULL, NULL, NULL };
        char e[200];
        for (int i = 0; i < u->nkeys; i++) k[i] = u->ini_keys[i];
        ini_set_keys(u->ini_path, k, nv, u->nkeys, e, sizeof(e));
    }
    for (int i = u->nfiles - 1; i >= 0; i--) remove(u->files[i]);
    if (u->dir[0]) {                                      // solo cartelle vuote create qui (rmdir non toglie altro)
        char p[1100];
        snprintf(p, sizeof(p), "%s", u->dir);
        rmdir(p);
    }
}

static bool undo_file(Undo* u, const char* path, const char* text, char* err, size_t en) {
    size_t pl = strlen(path);
    bool secret = pl >= 5 && !strcmp(path + pl - 5, "/.env");
    if (!write_file(path, text, secret)) { snprintf(err, en, "cannot write %s", path); return false; }
    if (u->nfiles < 4) snprintf(u->files[u->nfiles++], sizeof(u->files[0]), "%s", path);
    return true;
}

// CREATE DATABASE per un nome già controllato ([a-z0-9_]: niente da quotare oltre i backtick)
static bool db_execute_ok_create(const char* name, char* err, size_t en) {
    char sql[128];
    snprintf(sql, sizeof(sql), "CREATE DATABASE `%s`", name);
    QueryResult* r = db_execute(sql);
    bool ok = r && r->success;
    if (!ok) snprintf(err, en, "%s", r ? r->error : "out of memory");
    if (r) db_result_free(r);
    return ok;
}

static bool name_taken(const SiteRequest* rq) {
    SiteInfo* v = NULL;
    int n = sites_list(rq->web_dir, rq->ini_path, &v);
    bool t = n > 0 && find_name(v, n, rq->name) >= 0;
    sites_free(v);
    return t;
}

bool site_create(const SiteRequest* rq, SiteResult* res, char* err, size_t en) {
    memset(res, 0, sizeof(*res));
    if (!site_name_ok(rq->name)) { snprintf(err, en, "Site name: lowercase letters, digits and '-' (up to 63)"); return false; }
    if (name_taken(rq)) { snprintf(err, en, "A site called %s already exists", rq->name); return false; }
    bool folder_tpl = rq->tpl == TPL_STATIC || rq->tpl == TPL_PHP;
    if (folder_tpl && (!rq->web_dir || !rq->web_dir[0])) { snprintf(err, en, "Choose the web folder first"); return false; }
    if (rq->tpl == TPL_EXISTING && (!rq->folder || !is_dir(rq->folder))) { snprintf(err, en, "The folder does not exist"); return false; }
    if (rq->tpl == TPL_DEVSERVER && (rq->port <= 0 || rq->port > 65535)) { snprintf(err, en, "Port: 1-65535"); return false; }
    if (rq->command && strchr(rq->command, '\n')) { snprintf(err, en, "The command must be one line"); return false; }
    bool want_db = rq->make_db && rq->tpl != TPL_DEVSERVER;
    char dbname[64];
    snprintf(dbname, sizeof(dbname), "%s", rq->name);
    for (char* q = dbname; *q; q++) if (*q == '-') *q = '_';
    if (want_db) {
        NameList* l = db_list_databases();
        bool clash = false;
        for (int i = 0; l && i < l->count; i++) clash |= !strcasecmp(l->names[i], dbname);
        db_namelist_free(l);
        if (clash) { snprintf(err, en, "A database called %s already exists", dbname); return false; }
        if (!rq->db_password || strlen(rq->db_password) < 4) { snprintf(err, en, "Database password missing"); return false; }
    }

    Undo u;
    memset(&u, 0, sizeof(u));
    u.ini_path = rq->ini_path;
    char text[4096];
    // 1. cartella e pagina
    if (folder_tpl) {
        char made[1100];
        if (!make_dirs(rq->web_dir, made, sizeof(made))) { snprintf(err, en, "Cannot create the web folder %s", rq->web_dir); return false; }
        snprintf(res->folder, sizeof(res->folder), "%s/%s", rq->web_dir, rq->name);
        if (!make_dir(res->folder)) { snprintf(err, en, "Cannot create %s", res->folder); return false; }
        snprintf(u.dir, sizeof(u.dir), "%s", res->folder);
        char p[1200];
        if (rq->tpl == TPL_STATIC) {
            snprintf(p, sizeof(p), "%s/index.html", res->folder);
            snprintf(text, sizeof(text), STATIC_PAGE, rq->name, rq->name);
        } else {
            snprintf(p, sizeof(p), "%s/index.php", res->folder);
            snprintf(text, sizeof(text), PHP_PAGE, rq->name, rq->name, rq->name);
        }
        if (!undo_file(&u, p, text, err, en)) { undo_all(&u); return false; }
    } else if (rq->tpl == TPL_EXISTING) {
        snprintf(res->folder, sizeof(res->folder), "%s", rq->folder);
    }
    // 2. versione di PHP
    if (rq->php && rq->php[0] && res->folder[0] && folder_tpl) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/.php-version", res->folder);
        snprintf(text, sizeof(text), "%s\n", rq->php);
        if (!undo_file(&u, p, text, err, en)) { undo_all(&u); return false; }
    }
    // 3. righe di server.ini
    if (!folder_tpl) {
        const char* k[3]; const char* val[3];
        char tv[1100];
        int nk = 0;
        snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site.%s", rq->name);
        if (rq->tpl == TPL_EXISTING) snprintf(tv, sizeof(tv), "%s", rq->folder);
        else snprintf(tv, sizeof(tv), "http://127.0.0.1:%d", rq->port);
        k[nk] = u.ini_keys[nk]; val[nk++] = tv;
        if (rq->tpl == TPL_EXISTING && rq->php && rq->php[0]) {
            snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site_php.%s", rq->name);
            k[nk] = u.ini_keys[nk]; val[nk++] = rq->php;
        }
        if (rq->tpl == TPL_DEVSERVER && rq->command && rq->command[0]) {
            snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site_proc.%s", rq->name);
            k[nk] = u.ini_keys[nk]; val[nk++] = rq->command;
        }
        if (!ini_set_keys(rq->ini_path, k, val, nk, err, en)) { undo_all(&u); return false; }
        u.nkeys = nk;
        res->needs_restart = true;
    }
    // 4. database, utente, .env
    if (want_db) {
        if (!db_execute_ok_create(dbname, err, en)) { undo_all(&u); return false; }
        snprintf(u.db, sizeof(u.db), "%s", dbname);
        if (!db_user_create(dbname, rq->db_password, err, en)) { undo_all(&u); return false; }
        snprintf(u.user, sizeof(u.user), "%s", dbname);
        if (!db_grant(dbname, DB_PRIV_ALL, dbname, NULL, false, err, en)) { undo_all(&u); return false; }
        snprintf(res->db, sizeof(res->db), "%s", dbname);
        snprintf(res->db_user, sizeof(res->db_user), "%s", dbname);
        char p[1200];
        snprintf(p, sizeof(p), "%s/.env", res->folder);
        if (!is_file(p)) {
            snprintf(text, sizeof(text), "DB_CONNECTION=mysql\nDB_HOST=127.0.0.1\nDB_PORT=%d\nDB_DATABASE=%s\nDB_USERNAME=%s\nDB_PASSWORD=%s\n",
                     rq->mysql_port > 0 ? rq->mysql_port : 3306, dbname, dbname, rq->db_password);
            if (!undo_file(&u, p, text, err, en)) { undo_all(&u); memset(res, 0, sizeof(*res)); return false; }
            res->env_written = true;
        }
    }
    return true;
}

// ── versione di PHP e rimozione ──

bool site_set_php(const char* ini_path, const SiteInfo* s, const char* version, char* err, size_t en) {
    const char* ver = version && version[0] ? version : NULL;
    if (s->kind == SITE_FOLDER) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/.php-version", s->target);
        if (!ver) { if (is_file(p) && remove(p) != 0) { snprintf(err, en, "cannot remove %s", p); return false; } return true; }
        char t[64];
        snprintf(t, sizeof(t), "%s\n", ver);
        if (!write_new(p, t)) { snprintf(err, en, "cannot write %s", p); return false; }
        return true;
    }
    char key[96];
    snprintf(key, sizeof(key), "site_php.%s", s->name);
    const char* k[1] = { key }; const char* v[1] = { ver };
    return ini_set_keys(ini_path, k, v, 1, err, en);
}

bool site_remove(const char* ini_path, const char* name, char* err, size_t en) {
    char* ini = read_all(ini_path);
    char key[96], val[1100];
    snprintf(key, sizeof(key), "site.%s", name);
    bool found = ini && kv_get(ini, key, val, sizeof(val));
    free(ini);
    if (!found) { snprintf(err, en, "%s is a folder of the web folder: nothing to remove from the list", name); return false; }
    char k2[96], k3[96];
    snprintf(k2, sizeof(k2), "site_php.%s", name);
    snprintf(k3, sizeof(k3), "site_proc.%s", name);
    const char* k[3] = { key, k2, k3 }; const char* v[3] = { NULL, NULL, NULL };
    return ini_set_keys(ini_path, k, v, 3, err, en);
}
