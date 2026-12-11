/*
SCOPO: strumenti di sviluppo attorno a SegVault (vedi devtools.h).
*/
#include "devtools.h"
#include "sites.h"
#include "../server/fastcgi.h"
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

bool devtools_get_php(const char* exe_dir, char* err, size_t en) {
    err[0] = '\0';
#ifndef _WIN32
    (void)exe_dir;
    char cmd[200];
    if (devtools_install_cmd(DT_PHP, devtools_local_pkg_manager(), cmd, sizeof(cmd))) snprintf(err, en, "Install PHP with: %s", cmd);
    else snprintf(err, en, "Install php-cgi with the package manager of your distribution");
    return false;
#else
    if (!exe_dir || !exe_dir[0]) { snprintf(err, en, "The SegVault folder is unknown"); return false; }
    char php_dir[1100], zip[1100], exe[1200], log[1200];
    snprintf(php_dir, sizeof(php_dir), "%s\\php", exe_dir);
    snprintf(exe, sizeof(exe), "%s\\php-cgi.exe", php_dir);
    struct stat st;
    if (stat(exe, &st) == 0) return true;                // già lì
    snprintf(zip, sizeof(zip), "%s\\php-download.zip", exe_dir);
    snprintf(log, sizeof(log), "%s\\php-download.log", exe_dir);
    static const char* const vers[] = { "8.5", "8.4", "8.3" };
    bool got = false;
    for (size_t i = 0; i < sizeof(vers) / sizeof(vers[0]) && !got; i++) {
        char url[200];
        snprintf(url, sizeof(url), "https://windows.php.net/downloads/releases/latest/php-%s-nts-Win32-vs17-x64-latest.zip", vers[i]);
        const char* argv[] = { "curl", "-fsSL", "--retry", "2", "-o", zip, url, NULL };
        got = sites_run_wait(argv, exe_dir, log, 900) == 0;
    }
    if (!got) {
        remove(zip);
        snprintf(err, en, "PHP could not be downloaded (no internet, or curl missing: Windows 10 or later). Get the Non Thread Safe x64 zip from windows.php.net and extract it into %.600s", php_dir);
        return false;
    }
    _mkdir(php_dir);
    const char* tar[] = { "tar", "-xf", zip, "-C", php_dir, NULL };
    int rc = sites_run_wait(tar, exe_dir, log, 600);
    remove(zip);
    if (rc != 0 || stat(exe, &st) != 0) { snprintf(err, en, "The PHP zip could not be extracted into %.600s (see php-download.log)", php_dir); return false; }
    remove(log);
    return true;
#endif
}
