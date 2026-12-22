/*
SCOPO: i siti del server per il pannello della GUI (vedi sites.h).
*/
#include "sites.h"
#include "../bridge/db_api.h"
#include "../bridge/auth.h"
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
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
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
static char* read_cap(const char* path, size_t max) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    char* buf = malloc(max + 1);
    size_t n = buf ? fread(buf, 1, max + 1, f) : 0;
    fclose(f);
    if (!buf || n > max) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}
static char* read_all(const char* path) { return read_cap(path, INI_MAX); }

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
    snprintf(p, sizeof(p), "%s/wp-config.php", s->target);   // WordPress: il database è in wp-config.php
    if (!s->db[0] && (t = read_all(p))) {
        char* k = strstr(t, "'DB_NAME'");
        char* a = k ? strchr(k + 9, '\'') : NULL;
        char* b = a ? strchr(a + 1, '\'') : NULL;
        if (b && b - a - 1 < (long)sizeof(s->db)) snprintf(s->db, sizeof(s->db), "%.*s", (int)(b - a - 1), a + 1);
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

// ── comandi esterni (curl, tar, composer): senza shell, con un limite di tempo ──

// esegue argv (cercato nel PATH) nella cartella cwd (NULL = quella attuale), uscita e errori in log (NULL = scartati);
// il codice di uscita, -1 se non parte o supera timeout_s secondi (fermato)
bool sv_thread_cancelled(void);                  // src/table/heap.c: Annulla dell'attesa (ui_call) o del download

// processo figlio fino alla fine, al tempo scaduto o all'annullamento del thread (allora viene fermato subito)
static int run_wait(const char* const* argv, const char* cwd, const char* log, int timeout_s) {
#ifdef _WIN32
    char cmd[8192];
    size_t k = 0;
    bool bat = !strcmp(argv[0], "composer") || !strcmp(argv[0], "code") || !strcmp(argv[0], "npm") || !strcmp(argv[0], "npx");   // .bat / .cmd: solo tramite cmd /c
    if (bat) k += (size_t)snprintf(cmd, sizeof(cmd), "cmd.exe /c ");
    for (int i = 0; argv[i] && k < sizeof(cmd) - 4; i++)
        k += (size_t)snprintf(cmd + k, sizeof(cmd) - k, "%s\"%s\"", i ? " " : "", argv[i]);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE out = CreateFileA(log ? log : "NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, 0, NULL);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    si.hStdInput = INVALID_HANDLE_VALUE;
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, cwd, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) return -1;
    DWORD w = WAIT_TIMEOUT;
    for (long waited = 0; waited < (long)timeout_s * 1000 && !sv_thread_cancelled(); waited += 50)
        if ((w = WaitForSingleObject(pi.hProcess, 50)) != WAIT_TIMEOUT) break;
    DWORD code = (DWORD)-1;
    if (w == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return w == WAIT_OBJECT_0 ? (int)code : -1;
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open(log ? log : "/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int in = open("/dev/null", O_RDONLY);
        if (in >= 0) dup2(in, 0);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
        for (int i = 3; i < 1024; i++) close(i);
        if (cwd && chdir(cwd) != 0) _exit(126);
        execvp(argv[0], (char* const*)argv);
        _exit(127);
    }
    int st = 0;
    for (long waited = 0; ; waited += 50) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0) return -1;
        if (waited >= (long)timeout_s * 1000 || sv_thread_cancelled()) { kill(pid, SIGKILL); waitpid(pid, &st, 0); return -1; }
        struct timespec ts = { 0, 50 * 1000000L };
        nanosleep(&ts, NULL);
    }
#endif
}

int sites_run_wait(const char* const* argv, const char* cwd, const char* log, int timeout_s) { return run_wait(argv, cwd, log, timeout_s); }

bool sites_composer_available(void) {
    const char* argv[] = { "composer", "--version", NULL };
    return run_wait(argv, NULL, NULL, 60) == 0;
}

bool sites_npm_available(void) {
    const char* argv[] = { "npm", "--version", NULL };
    return run_wait(argv, NULL, NULL, 60) == 0;
}

void sites_database_url(char* out, size_t n, const char* user, const char* pw, int port, const char* db) {
    char enc[400];
    size_t k = 0;
    for (const unsigned char* c = (const unsigned char*)pw; *c && k + 4 < sizeof(enc); c++) {
        if (isalnum(*c) || strchr("-._~", *c)) enc[k++] = (char)*c;
        else k += (size_t)snprintf(enc + k, sizeof(enc) - k, "%%%02X", *c);
    }
    enc[k] = '\0';
    snprintf(out, n, "mysql://%s:%s@127.0.0.1:%d/%s", user, enc, port, db);
}

// cartella e tutto il suo contenuto (solo per la cartella di un sito creata in questa operazione); i collegamenti si
// tolgono senza seguirli
static void rm_tree(const char* path) {
    DIR* d = opendir(path);
    struct dirent* e;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        struct stat st;
#ifdef _WIN32
        bool dir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
#else
        bool dir = lstat(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
        if (dir) rm_tree(p);
        else remove(p);
    }
    if (d) closedir(d);
    rmdir(path);
}

// SHA-1 di un file in esadecimale minuscolo (40 + '\0'); false se non si legge
static bool file_sha1(const char* path, char hex[41]) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long n = ftell(f);
    rewind(f);
    unsigned char* buf = n > 0 && n < (256L << 20) ? malloc((size_t)n) : NULL;
    bool ok = buf && fread(buf, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    if (ok) {
        uint8_t d[20];
        auth_sha1(buf, (size_t)n, d);
        for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    }
    free(buf);
    return ok;
}

static bool download(const char* url, const char* out, char* err, size_t en) {
    const char* argv[] = { "curl", "-fsSL", "--proto", "=https", "--max-time", "600", "-o", out, url, NULL };
    int r = run_wait(argv, NULL, NULL, 660);
    if (r != 0) { snprintf(err, en, r == -1 ? "curl is missing or did not finish downloading %s" : "Download failed (%s): check the connection", url); return false; }
    return true;
}

// testo con ogni occorrenza di from sostituita (le occorrenze di "put your unique phrase here" ognuna con 64 caratteri
// diversi di salts); malloc'd
static char* replace_all(const char* text, const char* from, const char* to, const char* salts) {
    size_t fl = strlen(from), tl = to ? strlen(to) : 64, n = 0;
    for (const char* q = strstr(text, from); q; q = strstr(q + fl, from)) n++;
    char* out = malloc(strlen(text) + n * (tl + 1) + 1);
    if (!out) return NULL;
    size_t k = 0, i = 0;
    for (const char* q = text; ; ) {
        const char* h = strstr(q, from);
        if (!h) { strcpy(out + k, q); break; }
        memcpy(out + k, q, (size_t)(h - q)); k += (size_t)(h - q);
        if (to) { memcpy(out + k, to, tl); k += tl; }
        else { memcpy(out + k, salts + (i % 8) * 64, 64); k += 64; i++; }
        q = h + fl;
    }
    return out;
}

// righe KEY=VALUE del .env (anche "# KEY=..." commentate): sostituite dai valori nuovi; le altre restano. Privato
static bool env_merge(const char* path, const char* const* keys, const char* const* values, int n, char* err, size_t en) {
    char* old = read_all(path);
    size_t cap = (old ? strlen(old) : 0) + 2048;
    char* out = malloc(cap);
    if (!out) { free(old); snprintf(err, en, "out of memory"); return false; }
    size_t k = 0;
    for (const char* l = old; l && *l; ) {
        const char* nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl + 1 - l) : strlen(l);
        const char* c = l;
        while (*c == '#' || *c == ' ') c++;
        bool drop = false;
        for (int i = 0; i < n && !drop; i++) { size_t kl = strlen(keys[i]); drop = !strncmp(c, keys[i], kl) && c[kl] == '='; }
        if (!drop) { memcpy(out + k, l, len); k += len; if (!nl) out[k++] = '\n'; }
        l = nl ? nl + 1 : NULL;
    }
    for (int i = 0; i < n; i++) k += (size_t)snprintf(out + k, cap - k, "%s=%s\n", keys[i], values[i]);
    out[k] = '\0';
    free(old);
    bool ok = write_file(path, out, true);
    free(out);
    if (!ok) snprintf(err, en, "cannot write %s", path);
    return ok;
}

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
    char tree[1100];                                      // cartella del sito creata qui e riempita (WordPress, Laravel)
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
    if (u->tree[0]) rm_tree(u->tree);
    if (u->dir[0]) {                                      // solo cartelle vuote create qui (rmdir non toglie altro)
        char p[1100];
        snprintf(p, sizeof(p), "%s", u->dir);
        rmdir(p);
    }
}

static bool undo_file(Undo* u, const char* path, const char* text, char* err, size_t en) {
    size_t pl = strlen(path);
    bool secret = (pl >= 5 && !strcmp(path + pl - 5, "/.env")) || (pl >= 14 && !strcmp(path + pl - 14, "/wp-config.php"));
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

// WordPress nella cartella del sito (già creata, vuota): archivio scaricato o dato, SHA-1 controllato, estratto
static bool wordpress_files(const SiteRequest* rq, const char* folder, char* err, size_t en) {
    char arc[1200], shaf[1300], want[64] = "", got[41];
    bool dl = !rq->archive || !rq->archive[0];
    snprintf(arc, sizeof(arc), "%s/.%s-wordpress.tar.gz", rq->web_dir, rq->name);
    snprintf(shaf, sizeof(shaf), "%s.sha1", arc);
    if (dl) {
        if (!download("https://wordpress.org/latest.tar.gz.sha1", shaf, err, en)) return false;
        char* t = read_all(shaf);
        if (t) { snprintf(want, sizeof(want), "%.40s", t); free(t); }
        remove(shaf);
        if (!download("https://wordpress.org/latest.tar.gz", arc, err, en)) { remove(arc); return false; }
    } else {
        snprintf(arc, sizeof(arc), "%s", rq->archive);
        snprintf(want, sizeof(want), "%.40s", rq->archive_sha1 ? rq->archive_sha1 : "");
    }
    bool ok = strlen(want) == 40 && file_sha1(arc, got) && !strcasecmp(got, want);
    if (!ok) snprintf(err, en, "The WordPress archive does not match its SHA-1: not used");
    else {
        const char* argv[] = { "tar", "-xzf", arc, "--strip-components=1", "-C", folder, NULL };
        int r = run_wait(argv, NULL, NULL, 300);
        char sample[1200];
        snprintf(sample, sizeof(sample), "%s/wp-config-sample.php", folder);
        ok = r == 0 && is_file(sample);
        if (!ok) snprintf(err, en, r != 0 ? "tar could not extract the WordPress archive" : "The archive does not look like WordPress");
    }
    if (dl) remove(arc);
    return ok;
}

// wp-config.php dal campione: database, utente, password, host con la porta, otto chiavi casuali
static bool wordpress_config(Undo* u, const SiteRequest* rq, const char* folder, const char* db, char* err, size_t en) {
    char sample[1200], conf[1200], host[64];
    snprintf(sample, sizeof(sample), "%s/wp-config-sample.php", folder);
    snprintf(conf, sizeof(conf), "%s/wp-config.php", folder);
    snprintf(host, sizeof(host), "127.0.0.1:%d", rq->mysql_port > 0 ? rq->mysql_port : 3306);
    char* t = read_all(sample);
    if (!t) { snprintf(err, en, "cannot read %s", sample); return false; }
    const char* from[4] = { "database_name_here", "username_here", "password_here", "'localhost'" };
    char qhost[80];
    snprintf(qhost, sizeof(qhost), "'%s'", host);
    const char* to[4] = { db, db, rq->db_password, qhost };
    for (int i = 0; i < 5 && t; i++) {
        char* n = i < 4 ? replace_all(t, from[i], to[i], NULL) : replace_all(t, "put your unique phrase here", NULL, rq->salts);
        free(t);
        t = n;
    }
    if (!t) { snprintf(err, en, "out of memory"); return false; }
    bool ok = undo_file(u, conf, t, err, en);
    free(t);
    return ok;
}

// Laravel con composer create-project (nella cartella web, che crea la cartella del sito); uscita in un registro
static bool laravel_project(const SiteRequest* rq, char* err, size_t en) {
    char log[1200];
    snprintf(log, sizeof(log), "%s/.%s-composer.log", rq->web_dir, rq->name);
    const char* argv[] = { "composer", "create-project", "--no-interaction", "--prefer-dist", "laravel/laravel", rq->name, NULL };
    int r = run_wait(argv, rq->web_dir, log, 900);
    if (r != 0) { snprintf(err, en, "composer create-project failed (%d): see %.900s", r, log); return false; }
    remove(log);
    return true;
}

// Symfony con composer create-project
static bool symfony_project(const SiteRequest* rq, char* err, size_t en) {
    char log[1200];
    snprintf(log, sizeof(log), "%s/.%s-composer.log", rq->web_dir, rq->name);
    const char* argv[] = { "composer", "create-project", "--no-interaction", "--prefer-dist", "symfony/skeleton", rq->name, NULL };
    int r = run_wait(argv, rq->web_dir, log, 900);
    if (r != 0) { snprintf(err, en, "composer create-project (symfony) failed (%d): see %.900s", r, log); return false; }
    remove(log);
    return true;
}

// Drupal con composer create-project
static bool drupal_project(const SiteRequest* rq, char* err, size_t en) {
    char log[1200];
    snprintf(log, sizeof(log), "%s/.%s-composer.log", rq->web_dir, rq->name);
    const char* argv[] = { "composer", "create-project", "--no-interaction", "--prefer-dist", "drupal/recommended-project", rq->name, NULL };
    int r = run_wait(argv, rq->web_dir, log, 900);
    if (r != 0) { snprintf(err, en, "composer create-project (drupal) failed (%d): see %.900s", r, log); return false; }
    remove(log);
    return true;
}

// EC3: Next.js / SvelteKit con npx (create-next-app, sv create), con le dipendenze installate
// shortcut: dipende da npx e dalla rete, non provata nei test (solo porta e DATABASE_URL), da provare in CI con Node se si rompe
static bool node_project(const SiteRequest* rq, char* err, size_t en) {
    char log[1200];
    snprintf(log, sizeof(log), "%s/.%s-npx.log", rq->web_dir, rq->name);
    const char* next[] = { "npx", "--yes", "create-next-app@latest", rq->name, "--yes", "--use-npm", NULL };
    const char* sv[] = { "npx", "--yes", "sv", "create", rq->name, "--template", "minimal", "--types", "ts", "--no-add-ons", "--install", "npm", NULL };
    int r = run_wait(rq->tpl == TPL_NEXTJS ? next : sv, rq->web_dir, log, 900);
    if (r != 0) { snprintf(err, en, "npx %s failed (%d): see %.900s", rq->tpl == TPL_NEXTJS ? "create-next-app" : "sv create", r, log); return false; }
    remove(log);
    return true;
}

bool site_create(const SiteRequest* rq, SiteResult* res, char* err, size_t en) {
    memset(res, 0, sizeof(*res));
    if (!site_name_ok(rq->name)) { snprintf(err, en, "Site name: lowercase letters, digits and '-' (up to 63)"); return false; }
    if (name_taken(rq)) { snprintf(err, en, "A site called %s already exists", rq->name); return false; }
    bool folder_tpl = rq->tpl == TPL_STATIC || rq->tpl == TPL_PHP;
    bool app_tpl = rq->tpl == TPL_WORDPRESS || rq->tpl == TPL_LARAVEL || rq->tpl == TPL_SYMFONY || rq->tpl == TPL_DRUPAL;      // scaricati: cartella del sito riempita qui
    bool node_tpl = rq->tpl == TPL_NEXTJS || rq->tpl == TPL_SVELTEKIT;   // progetto nella cartella web, servito dal suo dev server
    bool web_tpl = folder_tpl || app_tpl;
    if ((web_tpl || node_tpl) && (!rq->web_dir || !rq->web_dir[0])) { snprintf(err, en, "Choose the web folder first"); return false; }
    if ((rq->tpl == TPL_LARAVEL || rq->tpl == TPL_SYMFONY || rq->tpl == TPL_DRUPAL) && !sites_composer_available()) {
        snprintf(err, en, "Composer is not installed (getcomposer.org): Laravel/Symfony/Drupal projects are created with it"); return false;
    }
    if (rq->tpl == TPL_WORDPRESS && (!rq->salts || strlen(rq->salts) < 8 * 64)) { snprintf(err, en, "Random keys missing"); return false; }
    if (rq->tpl == TPL_EXISTING && (!rq->folder || !is_dir(rq->folder))) { snprintf(err, en, "The folder does not exist"); return false; }
    if ((rq->tpl == TPL_DEVSERVER || node_tpl) && (rq->port <= 0 || rq->port > 65535)) { snprintf(err, en, "Port: 1-65535"); return false; }
    if (node_tpl && !sites_npm_available()) { snprintf(err, en, "Node.js and npm are not installed (nodejs.org): Next.js/SvelteKit projects are created with npx"); return false; }
    if (rq->command && strchr(rq->command, '\n')) { snprintf(err, en, "The command must be one line"); return false; }
    bool want_db = (rq->make_db || rq->tpl == TPL_WORDPRESS) && rq->tpl != TPL_DEVSERVER;   // WordPress vuole il database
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
    } else if (app_tpl || node_tpl) {
        if (!make_dirs(rq->web_dir, NULL, 0)) { snprintf(err, en, "Cannot create the web folder %s", rq->web_dir); return false; }
        snprintf(res->folder, sizeof(res->folder), "%s/%s", rq->web_dir, rq->name);
        if (is_dir(res->folder)) { snprintf(err, en, "%s already exists", res->folder); return false; }
        if (rq->tpl == TPL_WORDPRESS && !make_dir(res->folder)) { snprintf(err, en, "Cannot create %s", res->folder); return false; }
        snprintf(u.tree, sizeof(u.tree), "%s", res->folder);             // da qui in poi un errore toglie la cartella intera
        bool ok;
        if (rq->tpl == TPL_WORDPRESS) ok = wordpress_files(rq, res->folder, err, en);
        else if (rq->tpl == TPL_LARAVEL) ok = laravel_project(rq, err, en);
        else if (rq->tpl == TPL_SYMFONY) ok = symfony_project(rq, err, en);
        else if (rq->tpl == TPL_DRUPAL) ok = drupal_project(rq, err, en);
        else ok = node_project(rq, err, en);
        if (!ok) { undo_all(&u); memset(res, 0, sizeof(*res)); return false; }
    } else if (rq->tpl == TPL_EXISTING) {
        snprintf(res->folder, sizeof(res->folder), "%s", rq->folder);
    }
    // 2. versione di PHP
    if (rq->php && rq->php[0] && res->folder[0] && web_tpl) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/.php-version", res->folder);
        snprintf(text, sizeof(text), "%s\n", rq->php);
        if (!undo_file(&u, p, text, err, en)) { undo_all(&u); return false; }
    }
    // 3. righe di server.ini
    if (!web_tpl) {
        const char* k[3]; const char* val[3];
        char tv[1100], cmd[1400];
        int nk = 0;
        snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site.%s", rq->name);
        if (rq->tpl == TPL_EXISTING) snprintf(tv, sizeof(tv), "%s", rq->folder);
        else snprintf(tv, sizeof(tv), "http://127.0.0.1:%d", rq->port);
        k[nk] = u.ini_keys[nk]; val[nk++] = tv;
        if (rq->tpl == TPL_EXISTING && rq->php && rq->php[0]) {
            snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site_php.%s", rq->name);
            k[nk] = u.ini_keys[nk]; val[nk++] = rq->php;
        }
        if (node_tpl) {              // il processo di un sito proxy parte nella cartella del server: si entra nel progetto
#ifdef _WIN32
            const char* cd = "cd /d";
#else
            const char* cd = "cd";
#endif
            snprintf(cmd, sizeof(cmd), "%s \"%s\" && npm run dev -- --port %d %s", cd, res->folder, rq->port,
                     rq->tpl == TPL_NEXTJS ? "--hostname 127.0.0.1" : "--host 127.0.0.1 --strictPort");
        }
        const char* proc = node_tpl ? cmd : rq->tpl == TPL_DEVSERVER ? rq->command : NULL;
        if (proc && proc[0]) {
            snprintf(u.ini_keys[nk], sizeof(u.ini_keys[0]), "site_proc.%s", rq->name);
            k[nk] = u.ini_keys[nk]; val[nk++] = proc;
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
        char port[16];
        snprintf(port, sizeof(port), "%d", rq->mysql_port > 0 ? rq->mysql_port : 3306);
        if (rq->tpl == TPL_WORDPRESS) {
            if (!wordpress_config(&u, rq, res->folder, dbname, err, en)) { undo_all(&u); memset(res, 0, sizeof(*res)); return false; }
        } else if (rq->tpl == TPL_LARAVEL) {               // il .env di Laravel c'è già: si cambiano le righe DB_*
            const char* k[6] = { "DB_CONNECTION", "DB_HOST", "DB_PORT", "DB_DATABASE", "DB_USERNAME", "DB_PASSWORD" };
            const char* v[6] = { "mysql", "127.0.0.1", port, dbname, dbname, rq->db_password };
            if (!env_merge(p, k, v, 6, err, en)) { undo_all(&u); memset(res, 0, sizeof(*res)); return false; }
            res->env_written = true;
        } else if (node_tpl) {             // Next.js legge .env.local, SvelteKit .env ($env/static/private)
            char url[600];
            sites_database_url(url, sizeof(url), dbname, rq->db_password, rq->mysql_port > 0 ? rq->mysql_port : 3306, dbname);
            if (rq->tpl == TPL_NEXTJS) snprintf(p, sizeof(p), "%s/.env.local", res->folder);
            snprintf(text, sizeof(text), "DATABASE_URL=%s\nDB_HOST=127.0.0.1\nDB_PORT=%d\nDB_DATABASE=%s\nDB_USERNAME=%s\nDB_PASSWORD=%s\n",
                     url, rq->mysql_port > 0 ? rq->mysql_port : 3306, dbname, dbname, rq->db_password);
            if (!is_file(p)) {
                if (!undo_file(&u, p, text, err, en)) { undo_all(&u); memset(res, 0, sizeof(*res)); return false; }
                res->env_written = true;
            }
        } else if (!is_file(p)) {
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

// P4.22: la porta MySQL è cambiata. .env (DB_HOST locale e DB_PORT=old -> new, riga riscritta al suo posto) e
// wp-config.php ('127.0.0.1:old' / 'localhost:old') dei siti cartella. Gli altri valori restano come sono
int sites_update_mysql_port(const char* web_dir, const char* ini_path, int old_port, int new_port) {
    if (old_port <= 0 || new_port <= 0 || old_port == new_port) return 0;
    SiteInfo* v = NULL;
    int n = sites_list(web_dir, ini_path, &v);
    if (n < 0) return -1;
    int changed = 0;
    char path[1200], val[64], ops[16];
    snprintf(ops, sizeof(ops), "%d", old_port);
    for (int i = 0; i < n; i++) {
        if (v[i].kind == SITE_PROXY || !v[i].target[0]) continue;
        snprintf(path, sizeof(path), "%s/.env", v[i].target);
        char* t = is_file(path) ? read_all(path) : NULL;
        if (t && kv_get(t, "DB_HOST", val, sizeof(val)) && (!strcmp(val, "127.0.0.1") || !strcmp(val, "localhost")) &&
            kv_get(t, "DB_PORT", val, sizeof(val)) && !strcmp(val, ops)) {
            size_t cap = strlen(t) + 32, k = 0;
            char* out = malloc(cap);
            if (out) {
                for (const char* l = t; *l; ) {
                    const char* nl = strchr(l, '\n');
                    size_t len = nl ? (size_t)(nl + 1 - l) : strlen(l);
                    if (!strncmp(l, "DB_PORT=", 8)) {
                        bool crlf = len >= 2 && l[len - 2] == '\r';
                        k += (size_t)snprintf(out + k, cap - k, "DB_PORT=%d%s", new_port, nl ? (crlf ? "\r\n" : "\n") : "");
                    } else { memcpy(out + k, l, len); k += len; }
                    l += len;
                }
                out[k] = '\0';
                if (write_file(path, out, true)) changed++;
                free(out);
            }
        }
        free(t);
        snprintf(path, sizeof(path), "%s/wp-config.php", v[i].target);
        t = is_file(path) ? read_all(path) : NULL;
        if (t) {
            static const char* const hosts[] = { "127.0.0.1", "localhost" };
            bool hit = false;
            for (int h = 0; h < 2; h++) {
                char from[64], to[64];
                snprintf(from, sizeof(from), "'%s:%d'", hosts[h], old_port);
                snprintf(to, sizeof(to), "'%s:%d'", hosts[h], new_port);
                if (!strstr(t, from)) continue;
                char* r = replace_all(t, from, to, NULL);
                if (!r) break;
                free(t); t = r; hit = true;
            }
            if (hit && write_file(path, t, true)) changed++;
            free(t);
        }
    }
    sites_free(v);
    return changed;
}

// ── U5: NOME.test nel file hosts (riga "127.0.0.1 NOME.test # SegVault"; le righe altrui non si toccano) ──

static bool hosts_line_is(const char* l, size_t n, const char* name) {
    char want[128];
    int w = snprintf(want, sizeof(want), "127.0.0.1 %s.test # SegVault", name);
    if (n && l[n - 1] == '\r') n--;
    return w > 0 && (size_t)w == n && !memcmp(l, want, n);
}

bool sites_hosts_has(const char* text, const char* name) {
    for (const char* p = text; p && *p; ) {
        const char* e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (hosts_line_is(p, n, name)) return true;
        p = e ? e + 1 : NULL;
    }
    return false;
}

char* sites_hosts_edit(const char* text, const char* name, bool add) {
    size_t tl = strlen(text);
    char* out = malloc(tl + 160);
    if (!out) return NULL;
    size_t k = 0;
    for (const char* p = text; *p; ) {
        const char* e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p + 1) : strlen(p);
        if (!hosts_line_is(p, e ? n - 1 : n, name)) { memcpy(out + k, p, n); k += n; }
        p += n;
    }
    if (add) {
        const char* nl = strstr(text, "\r\n") ? "\r\n" : "\n";
        if (k && out[k - 1] != '\n') k += (size_t)sprintf(out + k, "%s", nl);
        k += (size_t)sprintf(out + k, "127.0.0.1 %s.test # SegVault%s", name, nl);
    }
    out[k] = '\0';
    return out;
}

bool sites_hosts_file_edit(const char* path, const char* name, bool add) {
    if (!site_name_ok(name) || strlen(name) > 63) return false;
    char* t = read_cap(path, 64u << 20);                 // i file hosts dei blocchi pubblicitari superano il MB
    if (!t) return false;
    char* n = sites_hosts_edit(t, name, add);
    bool ok = n && (!strcmp(n, t) || write_new(path, n));
    free(t); free(n);
    return ok;
}

const char* sites_hosts_path(void) {
#ifdef _WIN32
    static char p[MAX_PATH + 40];
    const char* r = getenv("SystemRoot");
    snprintf(p, sizeof(p), "%s\\System32\\drivers\\etc\\hosts", r && r[0] ? r : "C:\\Windows");
    return p;
#else
    return "/etc/hosts";
#endif
}

bool sites_hosts_file_has(const char* path, const char* name) {
    char* t = read_cap(path, 64u << 20);
    bool r = t && sites_hosts_has(t, name);
    free(t);
    return r;
}
