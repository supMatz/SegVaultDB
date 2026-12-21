/*
SCOPO: strumenti di sviluppo attorno a SegVault (vedi devtools.h).
*/
#include "devtools.h"
#include "sites.h"
#include "../server/fastcgi.h"
#include "../server/json.h"
#include "../server/procs.h"
#include "../bridge/auth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define PATH_SEP_CH ';'
#else
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#define PATH_SEP_CH ':'
#endif

static const DevTool TOOLS[DT_COUNT] = {
    { "PHP", "Runs the PHP sites (php-cgi)", NULL, "https://www.php.net/downloads.php", "https://windows.php.net/download/",
      { "php-cgi php-mysql", "php-cli php-mysqlnd", "php-cgi", "php8-fastcgi php8-mysql" } },
    { "Composer", "PHP packages; creates Laravel, Symfony and Drupal projects", "composer", "https://getcomposer.org/download/", NULL,
      { "composer", "composer", "composer", "php-composer2" } },
    { "Node.js", "npm and the dev servers of Vite, Next.js, Nuxt...", "node", "https://nodejs.org/en/download", NULL,
      { "nodejs npm", "nodejs npm", "nodejs npm", "nodejs-default npm-default" } },
    { "Git", "Version control; clone a project into the web folder", "git", "https://git-scm.com/downloads", NULL,
      { "git", "git", "git", "git" } },
    { "VS Code", "Code editor: the site cards open their folder in it", "code", "https://code.visualstudio.com/download", NULL,
      { NULL, NULL, "code", NULL } },
};

const DevTool* devtools_get(int id) { return id >= 0 && id < DT_COUNT ? &TOOLS[id] : NULL; }

const char* devtools_url(int id) {
    const DevTool* t = devtools_get(id);
    if (!t) return "";
#ifdef _WIN32
    if (t->url_win) return t->url_win;
#endif
    return t->url;
}

bool devtools_parse_version(const char* line, char* out, size_t n) {
    if (!line || !out || n < 2) return false;
    for (const char* p = line; *p; p++) {
        if (!isdigit((unsigned char)*p)) continue;
        if (p > line && (isalnum((unsigned char)p[-1]) && p[-1] != 'v')) continue;   // "x86_64", "vs17": non è l'inizio
        const char* e = p;
        while (isdigit((unsigned char)*e) || (*e == '.' && isdigit((unsigned char)e[1]))) e++;
        if (!memchr(p, '.', (size_t)(e - p))) { p = e - 1; continue; }   // un numero solo (un anno, "(64-bit)"): avanti
        size_t l = (size_t)(e - p);
        if (l >= n) l = n - 1;
        memcpy(out, p, l);
        out[l] = '\0';
        return true;
    }
    out[0] = '\0';
    return false;
}

// il valore di KEY= in os-release, senza virgolette
static void os_field(const char* text, const char* key, char* out, size_t n) {
    out[0] = '\0';
    size_t kl = strlen(key);
    for (const char* l = text; l && *l; ) {
        if (!strncmp(l, key, kl) && l[kl] == '=') {
            const char* v = l + kl + 1;
            if (*v == '"' || *v == '\'') v++;
            size_t i = 0;
            while (v[i] && v[i] != '\n' && v[i] != '"' && v[i] != '\'' && i + 1 < n) { out[i] = (char)tolower((unsigned char)v[i]); i++; }
            out[i] = '\0';
            return;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
}

static bool has_word(const char* list, const char* w) {
    size_t wl = strlen(w);
    for (const char* p = list; (p = strstr(p, w)); p += wl)
        if ((p == list || p[-1] == ' ') && (p[wl] == '\0' || p[wl] == ' ')) return true;
    return false;
}

PkgManager devtools_pkg_manager(const char* os_release) {
    if (!os_release) return PM_NONE;
    char id[64], like[192], all[260];
    os_field(os_release, "ID", id, sizeof(id));
    os_field(os_release, "ID_LIKE", like, sizeof(like));
    snprintf(all, sizeof(all), "%s %s", id, like);
    static const struct { const char* w; PkgManager pm; } map[] = {
        { "debian", PM_APT }, { "ubuntu", PM_APT }, { "linuxmint", PM_APT }, { "pop", PM_APT },
        { "fedora", PM_DNF }, { "rhel", PM_DNF }, { "centos", PM_DNF }, { "rocky", PM_DNF }, { "almalinux", PM_DNF },
        { "arch", PM_PACMAN }, { "manjaro", PM_PACMAN }, { "endeavouros", PM_PACMAN },
        { "suse", PM_ZYPPER }, { "opensuse", PM_ZYPPER }, { "opensuse-tumbleweed", PM_ZYPPER }, { "opensuse-leap", PM_ZYPPER },
    };
    // prima ID (la distribuzione stessa), poi ID_LIKE
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (has_word(id, map[i].w)) return map[i].pm;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (has_word(all, map[i].w)) return map[i].pm;
    return PM_NONE;
}

PkgManager devtools_local_pkg_manager(void) {
#ifdef _WIN32
    return PM_NONE;
#else
    FILE* f = fopen("/etc/os-release", "r");
    if (!f) f = fopen("/usr/lib/os-release", "r");
    if (!f) return PM_NONE;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return devtools_pkg_manager(buf);
#endif
}

bool devtools_install_cmd(int id, PkgManager pm, char* out, size_t n) {
    const DevTool* t = devtools_get(id);
    if (!t || pm < 0 || pm >= PM_COUNT || !t->pkg[pm]) { if (n) out[0] = '\0'; return false; }
    static const char* const pre[PM_COUNT] = { "sudo apt install ", "sudo dnf install ", "sudo pacman -S --needed ", "sudo zypper install " };
    snprintf(out, n, "%s%s", pre[pm], t->pkg[pm]);
    return true;
}

bool devtools_in_path(const char* exe) {
    const char* path = getenv("PATH");
    if (!exe || !exe[0] || !path) return false;
#ifdef _WIN32
    static const char* const ext[] = { ".exe", ".cmd", ".bat" };
#else
    static const char* const ext[] = { "" };
#endif
    while (*path) {
        const char* e = strchr(path, PATH_SEP_CH);
        size_t l = e ? (size_t)(e - path) : strlen(path);
        if (l > 0 && l < 900) {
            for (size_t k = 0; k < sizeof(ext) / sizeof(ext[0]); k++) {
                char full[1100];
                snprintf(full, sizeof(full), "%.*s/%s%s", (int)l, path, exe, ext[k]);
                struct stat st;
#ifdef _WIN32
                if (stat(full, &st) == 0 && (st.st_mode & S_IFREG)) return true;
#else
                if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, X_OK) == 0) return true;
#endif
            }
        }
        if (!e) break;
        path = e + 1;
    }
    return false;
}

// VS Code ha più nomi: quello ufficiale, la build libera di Arch, VSCodium
static const char* editor_exe(void) {
    static const char* const names[] = { "code", "code-oss", "codium" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (devtools_in_path(names[i])) return names[i];
    return NULL;
}

bool devtools_editor_available(void) { return editor_exe() != NULL; }

static void temp_file(char* out, size_t n, int id) {
#ifdef _WIN32
    char dir[MAX_PATH] = "";
    DWORD l = GetTempPathA(sizeof(dir), dir);
    if (l == 0 || l >= sizeof(dir)) snprintf(dir, sizeof(dir), ".\\");
    snprintf(out, n, "%ssegvault-probe-%lu-%d.txt", dir, (unsigned long)GetCurrentProcessId(), id);
#else
    const char* d = getenv("TMPDIR");
    snprintf(out, n, "%s/segvault-probe-%d-%d.txt", d && d[0] == '/' ? d : "/tmp", (int)getpid(), id);
#endif
}

bool devtools_probe(int id, const char* php_cgi, char* ver, size_t n) {
    const DevTool* t = devtools_get(id);
    if (n) ver[0] = '\0';
    if (!t) return false;
    char exe[1100];
    const char* arg = "--version";
    if (id == DT_PHP) {
        if (php_cgi && php_cgi[0]) snprintf(exe, sizeof(exe), "%s", php_cgi);
        else if (!fcgi_find_php_cgi(exe, sizeof(exe))) return false;
        arg = "-v";
    } else if (id == DT_VSCODE) {
        const char* e = editor_exe();
        if (!e) return false;
        snprintf(exe, sizeof(exe), "%s", e);
    } else {
        if (!devtools_in_path(t->exe)) return false;      // non c'è: niente processo da far partire
        snprintf(exe, sizeof(exe), "%s", t->exe);
    }
    char log[1200];
    temp_file(log, sizeof(log), id);
    const char* argv[] = { exe, arg, NULL };
    int rc = sites_run_wait(argv, NULL, log, 20);
    char line[256] = "";
    FILE* f = fopen(log, "r");
    if (f) {
        while (fgets(line, sizeof(line), f))               // la prima riga con un numero di versione (composer può
            if (devtools_parse_version(line, ver, n)) break;   // stampare prima un avviso)
        fclose(f);
    }
    remove(log);
    if (rc != 0 && !ver[0]) return false;
    if (!ver[0]) snprintf(ver, n, "?");
    return true;
}

bool devtools_open_in_editor(const char* folder) {
    const char* e = editor_exe();
    if (!e || !folder || !folder[0]) return false;
    for (const char* c = folder; *c; c++) if ((unsigned char)*c < ' ' || *c == '"') return false;
#ifdef _WIN32
    char cmd[1400];
    snprintf(cmd, sizeof(cmd), "cmd.exe /c %s \"%s\"", e, folder);   // code è code.cmd
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, NULL, NULL, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    pid_t pid = fork();                                  // doppio fork: l'editor non resta figlio dell'app
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            for (int i = 3; i < 1024; i++) close(i);
            execlp(e, e, folder, (char*)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    return true;
#endif
}

bool devtools_exe_dir(char* out, size_t n) {
    char p[1024] = "";
#ifdef _WIN32
    DWORD l = GetModuleFileNameA(NULL, p, sizeof(p));
    if (l == 0 || l >= sizeof(p)) return false;
#else
    ssize_t l = readlink("/proc/self/exe", p, sizeof(p) - 1);
    if (l <= 0) return false;
    p[l] = '\0';
#endif
    char* s = strrchr(p, '/');
#ifdef _WIN32
    char* b = strrchr(p, '\\');
    if (b > s) s = b;
#endif
    if (!s) return false;
    *s = '\0';
    snprintf(out, n, "%s", p);
    return true;
}

// ── PHP per Windows, verificato ──

static bool clean_zip_name(const char* z) {
    size_t l = strlen(z);
    if (l < 9 || l > 120 || strncmp(z, "php-", 4) || strcmp(z + l - 4, ".zip") || strstr(z, "..")) return false;
    for (const char* c = z; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '.' && *c != '-' && *c != '_') return false;
    return true;
}

bool devtools_php_release(const char* json, size_t len, const char* ver, char* zip, size_t zn, char sha[65], char* full, size_t fn) {
    if (zn) zip[0] = '\0';
    sha[0] = '\0';
    if (fn) full[0] = '\0';
    if (!json || !ver || !ver[0]) return false;
    char e[96];
    JsonVal* root = json_parse(json, len, e, sizeof(e));
    if (!root) return false;
    bool ok = false;
    const JsonVal* rel = root->type == JSON_OBJECT ? json_get(root, ver) : NULL;
    for (int i = 0; rel && rel->type == JSON_OBJECT && i < rel->count && !ok; i++) {
        const char* k = rel->keys[i];
        size_t kl = strlen(k);
        if (strncmp(k, "nts-", 4) || kl < 8 || strcmp(k + kl - 4, "-x64")) continue;   // nts-vs16-x64, nts-vs17-x64...
        const JsonVal* z = json_get(&rel->items[i], "zip");
        const JsonVal* p = z ? json_get(z, "path") : NULL;
        const JsonVal* h = z ? json_get(z, "sha256") : NULL;
        if (!p || !h || p->type != JSON_STRING || h->type != JSON_STRING || h->len != 64 || !clean_zip_name(p->str)) continue;
        bool hex = true;
        for (int j = 0; j < 64; j++) {
            if (!isxdigit((unsigned char)h->str[j])) { hex = false; break; }
            sha[j] = (char)tolower((unsigned char)h->str[j]);
        }
        sha[64] = '\0';
        if (!hex) { sha[0] = '\0'; continue; }
        snprintf(zip, zn, "%s", p->str);
        const JsonVal* fv = json_get(rel, "version");
        if (fn && fv && fv->type == JSON_STRING) snprintf(full, fn, "%.23s", fv->str);
        ok = strlen(zip) == strlen(p->str);
    }
    json_free(root);
    if (!ok) { if (zn) zip[0] = '\0'; sha[0] = '\0'; if (fn) full[0] = '\0'; }
    return ok;
}

bool devtools_file_sha256(const char* path, char hex[65]) {
    hex[0] = '\0';
    FILE* f = path ? fopen(path, "rb") : NULL;
    if (!f) return false;
    size_t cap = 1 << 20, n = 0;
    unsigned char* buf = malloc(cap);
    bool ok = buf != NULL;
    while (ok) {
        if (n == cap) {
            if (cap >= ((size_t)1 << 30)) { ok = false; break; }   // oltre 1 GiB non è uno zip di PHP
            unsigned char* nb = realloc(buf, cap * 2);
            if (!nb) { ok = false; break; }
            buf = nb; cap *= 2;
        }
        size_t r = fread(buf + n, 1, cap - n, f);
        n += r;
        if (r == 0) { ok = !ferror(f); break; }
    }
    fclose(f);
    if (ok) {
        uint8_t d[32];
        auth_sha256(buf, n, d);
        for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
    }
    free(buf);
    return ok;
}

bool devtools_verify_file(const char* path, const char* sha, char* err, size_t en) {
    char got[65];
    if (!devtools_file_sha256(path, got)) { snprintf(err, en, "The download could not be read"); remove(path); return false; }
    if (!sha || strlen(sha) != 64) { snprintf(err, en, "No checksum to verify the download with"); remove(path); return false; }
    for (int i = 0; i < 64; i++)
        if (got[i] != tolower((unsigned char)sha[i])) {
            snprintf(err, en, "The download does not match its published SHA-256 checksum and was deleted (damaged or tampered with)");
            remove(path);
            return false;
        }
    return true;
}

bool devtools_get_php(const char* exe_dir, const char* ver, char* err, size_t en) {
    err[0] = '\0';
#ifndef _WIN32
    (void)exe_dir; (void)ver;
    char cmd[200];
    if (devtools_install_cmd(DT_PHP, devtools_local_pkg_manager(), cmd, sizeof(cmd))) snprintf(err, en, "Install PHP with: %s", cmd);
    else snprintf(err, en, "Install php-cgi with the package manager of your distribution");
    return false;
#else
    if (!exe_dir || !exe_dir[0]) { snprintf(err, en, "The SegVault folder is unknown"); return false; }
    if (ver && (!isdigit((unsigned char)ver[0]) || strlen(ver) > 8 || strspn(ver, "0123456789.") != strlen(ver))) {
        snprintf(err, en, "Not a PHP version: %.20s", ver); return false;
    }
    char base[1100], php_dir[1120], zip[1100], exe[1200], log[1200], rj[1100];
    snprintf(base, sizeof(base), "%s\\php", exe_dir);
    if (ver) snprintf(php_dir, sizeof(php_dir), "%s\\%s", base, ver);
    else snprintf(php_dir, sizeof(php_dir), "%s", base);
    snprintf(exe, sizeof(exe), "%s\\php-cgi.exe", php_dir);
    struct stat st;
    if (stat(exe, &st) == 0) return true;                // già lì
    snprintf(zip, sizeof(zip), "%s\\php-download.zip", exe_dir);
    snprintf(log, sizeof(log), "%s\\php-download.log", exe_dir);
    snprintf(rj, sizeof(rj), "%s\\php-releases.json", exe_dir);
    // l'elenco ufficiale: nome dello zip e SHA-256 di ogni versione (windows.php.net rimanda a downloads.php.net)
    const char* ra[] = { "curl", "-fsSL", "--retry", "2", "-o", rj, "https://downloads.php.net/~windows/releases/releases.json", NULL };
    char* json = NULL;
    size_t jl = 0;
    if (sites_run_wait(ra, exe_dir, log, 120) == 0) {
        FILE* f = fopen(rj, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < (4L << 20) && (json = malloc((size_t)sz + 1)) != NULL) {
                jl = fread(json, 1, (size_t)sz, f);
                json[jl] = '\0';
            }
            fclose(f);
        }
    }
    remove(rj);
    if (!json) {
        snprintf(err, en, "The list of PHP releases could not be downloaded (no internet, or curl missing: Windows 10 or later). Get the Non Thread Safe x64 zip from windows.php.net and extract it into %.600s", php_dir);
        return false;
    }
    static const char* const latest[] = { "8.5", "8.4", "8.3" };
    char name[128] = "", sha[65] = "", full[24] = "";
    bool found = false;
    if (ver) found = devtools_php_release(json, jl, ver, name, sizeof(name), sha, full, sizeof(full));
    else for (size_t i = 0; i < sizeof(latest) / sizeof(latest[0]) && !found; i++)
        found = devtools_php_release(json, jl, latest[i], name, sizeof(name), sha, full, sizeof(full));
    free(json);
    if (!found) { snprintf(err, en, "PHP %.20s is not in the list of Windows releases", ver ? ver : "8.x"); return false; }
    char url[300];
    snprintf(url, sizeof(url), "https://downloads.php.net/~windows/releases/%s", name);
    const char* da[] = { "curl", "-fsSL", "--retry", "2", "-o", zip, url, NULL };
    if (sites_run_wait(da, exe_dir, log, 900) != 0) {
        remove(zip);
        snprintf(err, en, "PHP %s could not be downloaded (see php-download.log)", full[0] ? full : name);
        return false;
    }
    if (!devtools_verify_file(zip, sha, err, en)) return false;
    _mkdir(base);
    _mkdir(php_dir);
    const char* tar[] = { "tar", "-xf", zip, "-C", php_dir, NULL };
    int rc = sites_run_wait(tar, exe_dir, log, 600);
    remove(zip);
    if (rc != 0 || stat(exe, &st) != 0) { snprintf(err, en, "The PHP zip could not be extracted into %.600s (see php-download.log)", php_dir); return false; }
    remove(log);
    return true;
#endif
}

// ── cloudflared, verificato (U6) ──

// l'asset want di una risposta releases/latest di GitHub, solo se il suo indirizzo comincia con pre
static bool gh_asset(const char* json, size_t len, const char* pre, const char* want, char* url, size_t un, char sha[65]) {
    if (un) url[0] = '\0';
    sha[0] = '\0';
    if (!json || !want || !want[0]) return false;
    char e[96];
    JsonVal* root = json_parse(json, len, e, sizeof(e));
    if (!root) return false;
    size_t pl = strlen(pre);
    const JsonVal* as = root->type == JSON_OBJECT ? json_get(root, "assets") : NULL;
    bool ok = false;
    for (int i = 0; as && as->type == JSON_ARRAY && i < as->count && !ok; i++) {
        const JsonVal* nm = json_get(&as->items[i], "name");
        const JsonVal* u = json_get(&as->items[i], "browser_download_url");
        const JsonVal* d = json_get(&as->items[i], "digest");
        if (!nm || !u || !d || nm->type != JSON_STRING || u->type != JSON_STRING || d->type != JSON_STRING || strcmp(nm->str, want)) continue;
        // solo un indirizzo del progetto, senza caratteri da shell: curl lo riceve come argomento
        if (strncmp(u->str, pre, pl) || u->len >= un || strspn(u->str, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:/.-_") != u->len) continue;
        if (d->len != 71 || strncmp(d->str, "sha256:", 7)) continue;
        bool hex = true;
        for (int j = 0; j < 64 && hex; j++) { hex = isxdigit((unsigned char)d->str[7 + j]) != 0; sha[j] = (char)tolower((unsigned char)d->str[7 + j]); }
        sha[64] = '\0';
        if (!hex) { sha[0] = '\0'; continue; }
        snprintf(url, un, "%s", u->str);
        ok = true;
    }
    json_free(root);
    return ok;
}

bool devtools_cloudflared_asset(const char* json, size_t len, const char* want, char* url, size_t un, char sha[65]) {
    return gh_asset(json, len, "https://github.com/cloudflare/cloudflared/releases/download/", want, url, un, sha);
}

// scarica l'API releases/latest (api) con curl in base.release.json; il testo (da liberare) o NULL. Errori in base.log
static char* gh_latest(const char* api, const char* dir, const char* base, size_t* jl) {
    char rj[1100], log[1100];
    snprintf(rj, sizeof(rj), "%s.release.json", base);
    snprintf(log, sizeof(log), "%s.log", base);
    const char* ra[] = { "curl", "-fsSL", "--proto", "=https", "--retry", "2", "-o", rj, api, NULL };
    char* json = NULL;
    *jl = 0;
    if (sites_run_wait(ra, dir, log, 120) == 0) {
        FILE* f = fopen(rj, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < (4L << 20) && (json = malloc((size_t)sz + 1)) != NULL) {
                *jl = fread(json, 1, (size_t)sz, f);
                json[*jl] = '\0';
            }
            fclose(f);
        }
    }
    remove(rj);
    return json;
}

// sv_cloudflared_local in dest e la sua cartella in dir (~/.local/share/segvault), creata con quelle sopra
static bool data_dir(char* dest, size_t dn, char* dir, size_t n) {
    sv_cloudflared_local(dest, dn);
    snprintf(dir, n, "%s", dest);
    char* sl = strrchr(dir, '/');
#ifdef _WIN32
    char* bs = strrchr(dir, '\\');
    if (!sl || (bs && bs > sl)) sl = bs;
#endif
    if (!sl) return false;
    *sl = '\0';
    for (char* c = dir + 1; ; c++) {
        bool end = *c == '\0';
        if (end || *c == '/' || *c == '\\') {
            char keep = *c;
            *c = '\0';
#ifdef _WIN32
            _mkdir(dir);
#else
            mkdir(dir, 0700);
#endif
            *c = keep;
        }
        if (end) break;
    }
    return true;
}

bool devtools_get_cloudflared(char* err, size_t en) {
    err[0] = '\0';
    const char* want =
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        "cloudflared-windows-amd64.exe";
#elif defined(__linux__) && defined(__x86_64__)
        "cloudflared-linux-amd64";
#elif defined(__linux__) && defined(__aarch64__)
        "cloudflared-linux-arm64";
#else
        NULL;   // shortcut: macOS ha solo i .tgz; lì serve "brew install cloudflared"
#endif
    if (!want) { snprintf(err, en, "Install cloudflared (on macOS: brew install cloudflared), then share again"); return false; }
    char dest[1024], dir[1024], tmp[1100], log[1100];
    if (!data_dir(dest, sizeof(dest), dir, sizeof(dir))) { snprintf(err, en, "No folder for cloudflared"); return false; }
    snprintf(tmp, sizeof(tmp), "%s.download", dest);
    snprintf(log, sizeof(log), "%s.log", dest);
    size_t jl;
    char* json = gh_latest("https://api.github.com/repos/cloudflare/cloudflared/releases/latest", dir, dest, &jl);
    char url[400], sha[65];
    bool found = json && devtools_cloudflared_asset(json, jl, want, url, sizeof(url), sha);
    free(json);
    if (!found) { snprintf(err, en, "The latest cloudflared release could not be read from GitHub (no internet, or curl missing)"); return false; }
    const char* da[] = { "curl", "-fsSL", "--proto", "=https", "--retry", "2", "-o", tmp, url, NULL };
    if (sites_run_wait(da, dir, log, 900) != 0) { remove(tmp); snprintf(err, en, "cloudflared could not be downloaded (see %.600s)", log); return false; }
    if (!devtools_verify_file(tmp, sha, err, en)) return false;
#ifdef _WIN32
    remove(dest);                                        // rename non sostituisce un file su Windows
#else
    chmod(tmp, 0755);
#endif
    if (rename(tmp, dest) != 0) { remove(tmp); snprintf(err, en, "cloudflared could not be saved as %.600s", dest); return false; }
    remove(log);
    return true;
}

// ── aggiornamento di SegVault dall'ultima release su GitHub ──

int devtools_version_cmp(const char* a, const char* b) {
    if (*a == 'v') a++;
    if (*b == 'v') b++;
    for (int i = 0; i < 3; i++) {
        char *ea, *eb;
        long x = strtol(a, &ea, 10), y = strtol(b, &eb, 10);
        if (x != y) return x < y ? -1 : 1;
        a = *ea == '.' ? ea + 1 : ea;
        b = *eb == '.' ? eb + 1 : eb;
    }
    return 0;
}

bool devtools_release_tag(const char* json, size_t len, char* tag, size_t tn) {
    tag[0] = '\0';
    char e[96];
    JsonVal* root = json ? json_parse(json, len, e, sizeof(e)) : NULL;
    if (!root) return false;
    const JsonVal* t = root->type == JSON_OBJECT ? json_get(root, "tag_name") : NULL;
    bool ok = t && t->type == JSON_STRING && t->len > 0 && t->len < tn && t->len < 24 &&
              strspn(t->str, "v0123456789.") == t->len && isdigit((unsigned char)t->str[t->str[0] == 'v']);
    if (ok) snprintf(tag, tn, "%s", t->str);
    json_free(root);
    return ok;
}

int devtools_update(bool apply, char* tag, size_t tn, char* err, size_t en) {
    err[0] = '\0';
    tag[0] = '\0';
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    static const char* const NAMES[2] = { "segvault.exe", "segvault-server.exe" };
#elif defined(__linux__) && defined(__x86_64__)
    static const char* const NAMES[2] = { "segvault", "segvault-server" };
#else
    static const char* const NAMES[2] = { NULL, NULL };   // le release hanno solo Windows e Linux x86_64
#endif
    if (!NAMES[0]) { snprintf(err, en, "There is no SegVault release build for this system: update it from the sources"); return -1; }
    char dest[1024], dir[1024], base[1100];
    if (!data_dir(dest, sizeof(dest), dir, sizeof(dir))) { snprintf(err, en, "No folder for the update check"); return -1; }
    snprintf(base, sizeof(base), "%s/segvault-update", dir);
    size_t jl;
    char* json = gh_latest("https://api.github.com/repos/supMatz/SegVaultDB/releases/latest", dir, base, &jl);
    if (!json || !devtools_release_tag(json, jl, tag, tn)) {
        free(json);
        snprintf(err, en, "The latest SegVault release could not be read from GitHub (no internet, or curl missing)");
        return -1;
    }
    char log[1120];
    snprintf(log, sizeof(log), "%s.log", base);
    remove(log);
    if (devtools_version_cmp(tag, SV_VERSION_STR) <= 0) { free(json); return 0; }
    if (!apply) { free(json); return 1; }
    char ed[1024], path[2][1100], tmp[2][1200];
    if (!devtools_exe_dir(ed, sizeof(ed))) { free(json); snprintf(err, en, "The folder of SegVault is not known"); return -1; }
    int n = 0;
    for (int i = 0; i < 2; i++) {
        char url[400], sha[65], old[1200];
        snprintf(path[n], sizeof(path[n]), "%s/%s", ed, NAMES[i]);
        snprintf(tmp[n], sizeof(tmp[n]), "%.1099s.download", path[n]);
        snprintf(old, sizeof(old), "%.1099s.old", path[n]);
        remove(old);                                     // l'eseguibile sostituito l'ultima volta su Windows
        struct stat st;
        if (i > 0 && stat(path[n], &st) != 0) continue;  // il server si aggiorna solo se è accanto all'app
        if (!gh_asset(json, jl, "https://github.com/supMatz/SegVaultDB/releases/download/", NAMES[i], url, sizeof(url), sha)) {
            snprintf(err, en, "The release %.40s has no verified %s", tag, NAMES[i]);
            break;
        }
        const char* da[] = { "curl", "-fsSL", "--proto", "=https", "--retry", "2", "-o", tmp[n], url, NULL };
        if (sites_run_wait(da, dir, log, 900) != 0) {
            remove(tmp[n]);
            FILE* w = fopen(tmp[n], "wb");               // distingue una cartella di sola lettura da un download fallito
            if (w) { fclose(w); remove(tmp[n]); snprintf(err, en, "%s could not be downloaded (see %.600s)", NAMES[i], log); }
            else snprintf(err, en, "SegVault is in %.600s, which this user cannot change: update it with your package manager", ed);
            break;
        }
        if (!devtools_verify_file(tmp[n], sha, err, en)) break;
        n++;
    }
    free(json);
    if (err[0]) { for (int i = 0; i < n; i++) remove(tmp[i]); return -1; }
    for (int i = 0; i < n; i++) {                        // tutti scaricati e verificati: ora si sostituiscono
#ifdef _WIN32
        char old[1200];
        snprintf(old, sizeof(old), "%.1099s.old", path[i]);
        rename(path[i], old);                            // un .exe in uso non si cancella, ma si rinomina
#else
        chmod(tmp[i], 0755);
#endif
        if (rename(tmp[i], path[i]) != 0) { snprintf(err, en, "%.600s could not be replaced", path[i]); return -1; }
    }
    remove(log);
    return 2;
}
