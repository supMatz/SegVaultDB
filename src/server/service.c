/*
SCOPO: segvault-server come servizio dell'utente (vedi service.h).
*/
#include "common.h"
#include "service.h"
#include "platform_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
  #include <windows.h>
  #include <direct.h>
#else
  #include <unistd.h>
  #include <limits.h>
#endif
#ifdef __APPLE__
  #include <mach-o/dyld.h>
#endif

// opzioni seguite da un percorso (da rendere assoluto: il servizio parte da un'altra cartella)
static bool path_option(const char* a) {
    static const char* const P[] = { "--static", "--audit", "--slow-log", "--backup-dir", "--mail-dir", "--cert-dir",
                                     "--mysql-socket", "--mail-relay-ca" };
    for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) if (!strcmp(a, P[i])) return true;
    return false;
}

// opzioni seguite da un valore (non un percorso). Una dimenticata qui = il suo valore preso per la cartella dati:
// tests/test_service.c confronta l'elenco con le opzioni di main.c
static bool value_option(const char* a) {
    static const char* const V[] = { "-p", "--port", "-b", "--bind", "-d", "--database", "--cors",
                                     "--php-fcgi", "--php-workers", "--api-prefix", "--max-body", "--timeout",
                                     "--mysql-port", "--backup-every", "--backup-keep", "--mail-port", "--https-port", "--site-php",
                                     "--long-query-time", "--max-header-size", "--max-per-address", "--max-connections",
                                     "--max-http-connections", "--synchronous", "--cache-size", "--index-memory",
                                     "--replica-of", "--replica-user", "--replica-from", "--site-proc", "--share",
                                     "--mail-max-mb", "--mail-relay", "--redis-port", "--redis-max-mb" };
    for (size_t i = 0; i < sizeof(V) / sizeof(V[0]); i++) if (!strcmp(a, V[i])) return true;
    return false;
}

static void absolute(const char* in, char* out, size_t n) {
#ifdef _WIN32
    if (!_fullpath(out, in, n)) snprintf(out, n, "%s", in);
#else
    char tmp[PATH_MAX];
    if (in[0] == '/' || !in[0]) { snprintf(out, n, "%s", in); return; }
    if (realpath(in, tmp)) { snprintf(out, n, "%s", tmp); return; }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) snprintf(out, n, "%.2000s/%.2000s", cwd, in);   // non esiste ancora (cartella dati nuova)
    else snprintf(out, n, "%s", in);
#endif
}

static bool self_path(char* out, size_t n) {
#ifdef _WIN32
    DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
    return k > 0 && k < n;
#elif defined(__APPLE__)
    uint32_t k = (uint32_t)n;                            // (niente /proc su macOS)
    return _NSGetExecutablePath(out, &k) == 0;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    if (k <= 0) return false;
    out[k] = '\0';
    return true;
#endif
}

// argomenti per il servizio (assoluti), ognuno separato: argv_out[i] punto in buf. --token non è fra gli argomenti
// (sulla riga di comando di un processo lo legge ogni utente della macchina, /proc/PID/cmdline): va in *token e il
// servizio lo riceve nell'ambiente (SEGVAULT_TOKEN), nel file dell'unità / plist leggibile solo dall'utente
static int build_args(int argc, char** argv, char* buf, size_t bufsz, char** out, int max, char* token, size_t tokn) {
    size_t used = 0;
    int n = 0;
    token[0] = '\0';
    for (int i = 0; i < argc && n < max - 2; i++) {        // (un'opzione con valore aggiunge due voci, più il NULL finale)
        const char* a = argv[i];
        char tmp[4096];
        if (!strcmp(a, "--install-service") || !strcmp(a, "--uninstall-service") || !strcmp(a, "--background")) continue;
        if ((!strcmp(a, "-t") || !strcmp(a, "--token")) && i + 1 < argc) { snprintf(token, tokn, "%s", argv[++i]); continue; }
        if ((path_option(a) || !strcmp(a, "--php") || !strcmp(a, "--site") || !strcmp(a, "--php-version")) && i + 1 < argc) {
            if (used + strlen(a) + 1 > bufsz) break;
            out[n++] = strcpy(buf + used, a);
            used += strlen(a) + 1;
            const char* v = argv[++i];
            if (!strcmp(a, "--php") && !strcmp(v, "auto")) snprintf(tmp, sizeof(tmp), "auto");
            else if (!strcmp(a, "--php-version")) {              // VERSIONE=percorso di php-cgi
                const char* eq = strchr(v, '=');
                char ab[3000];
                if (eq) { absolute(eq + 1, ab, sizeof(ab)); snprintf(tmp, sizeof(tmp), "%.*s=%s", (int)(eq - v), v, ab); }
                else snprintf(tmp, sizeof(tmp), "%s", v);
            } else if (!strcmp(a, "--site")) {
                const char* eq = strchr(v, '=');
                const char* tg = eq ? eq + 1 : "";
                if (eq && strncmp(tg, "http", 4) && strspn(tg, "0123456789") != strlen(tg)) {
                    char ab[3000];
                    absolute(tg, ab, sizeof(ab));
                    snprintf(tmp, sizeof(tmp), "%.*s=%s", (int)(eq - v), v, ab);
                } else snprintf(tmp, sizeof(tmp), "%s", v);
            } else absolute(v, tmp, sizeof(tmp));
        } else if (value_option(a) && i + 1 < argc) {
            if (used + strlen(a) + 1 > bufsz) break;
            out[n++] = strcpy(buf + used, a);
            used += strlen(a) + 1;
            snprintf(tmp, sizeof(tmp), "%s", argv[++i]);
        } else if (a[0] == '-') snprintf(tmp, sizeof(tmp), "%s", a);
        else absolute(a, tmp, sizeof(tmp));                      // la cartella dati
        if (used + strlen(tmp) + 1 > bufsz) break;
        out[n++] = strcpy(buf + used, tmp);
        used += strlen(tmp) + 1;
    }
    out[n] = NULL;
    return n;
}

// cartella dati dagli argomenti (l'ultimo argomento che non è un'opzione), "./data" se manca
static void data_dir_of(char** args, int n, char* out, size_t sz) {
    snprintf(out, sz, "data");
    for (int i = 0; i < n; i++) {
        if (path_option(args[i]) || value_option(args[i]) || !strcmp(args[i], "--php") || !strcmp(args[i], "--site") ||
            !strcmp(args[i], "--php-version")) { i++; continue; }
        if (args[i][0] != '-') snprintf(out, sz, "%s", args[i]);
    }
}

#ifndef _WIN32
// quello che il server legge dall'ambiente: il servizio non eredita l'ambiente di questa shell. NULL = non c'è
static const struct { const char* name; bool path; } ENVS[] = {
    { "SEGVAULT_TOKEN", false }, { "SEGVAULT_TOKEN_FILE", true },
    { "SEGVAULT_ROOT_PASSWORD", false }, { "SEGVAULT_ROOT_PASSWORD_FILE", true },
    { "SEGVAULT_REPLICA_PASSWORD", false }, { "SEGVAULT_REPLICA_PASSWORD_FILE", true },
    { "SEGVAULT_MAIL_RELAY_PASSWORD", false }, { "SEGVAULT_PHP_CGI", true }, { "SEGVAULT_PHP_DIR", true }, { "SEGVAULT_CLOUDFLARED", true },
};
#define N_ENVS ((int)(sizeof(ENVS) / sizeof(ENVS[0])))
static const char* env_value(int i, const char* token, char* tmp, size_t n) {
    const char* v = i == 0 && token[0] ? token : getenv(ENVS[i].name);
    if (!v || !v[0]) return NULL;
    if (!ENVS[i].path) return v;
    absolute(v, tmp, n);
    return tmp;
}
#endif

#if defined(__APPLE__)
// testo in un file plist (XML): & < > protetti (un percorso con "&" rendeva il plist illeggibile)
static void xml_put(FILE* f, const char* s) {
    for (; *s; s++) {
        if (*s == '&') fputs("&amp;", f);
        else if (*s == '<') fputs("&lt;", f);
        else if (*s == '>') fputs("&gt;", f);
        else fputc(*s, f);
    }
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
// testo fra virgolette in un'unità systemd: "\" e '"' protetti, '%' raddoppiato; '$' solo negli argomenti di ExecStart
// (lì systemd espande le variabili, in Environment= e nel percorso del programma no)
static void unit_put(FILE* f, const char* s, bool arg) {
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        if (*s == '%' || (arg && *s == '$')) fputc(*s, f);
        if (*s == '\n') fputs("\\n", f);
        else fputc(*s, f);
    }
}
#endif

int sv_service_install(int argc, char** argv, char* out, size_t outsz) {
    for (int i = 0; i < argc; i++)
        if (!strcmp(argv[i], "--import") || !strcmp(argv[i], "--dump")) {   // (a ogni accesso si ripeterebbe)
            snprintf(out, outsz, "%s runs once: run it without --install-service\n", argv[i]);
            return 1;
        }
    char exe[2048];
    if (!self_path(exe, sizeof(exe))) { snprintf(out, outsz, "cannot find this program's path\n"); return 1; }
    static char buf[32768];
    char* args[256];
    char token[512];
    int n = build_args(argc, argv, buf, sizeof(buf), args, 256, token, sizeof(token));
#ifdef _WIN32
    if (!token[0]) { const char* et = getenv("SEGVAULT_TOKEN"); if (et) snprintf(token, sizeof(token), "%s", et); }
#else
    char sv[4096];
#endif
    char data[4096];
    data_dir_of(args, n, data, sizeof(data));
    bool has_data = false;
    for (int i = 0; i < n; i++) if (!strcmp(args[i], data)) has_data = true;
    char abs_data[4096];
    absolute(data, abs_data, sizeof(abs_data));
    if (!has_data && n < 255) { args[n++] = abs_data; args[n] = NULL; }
#ifdef _WIN32
    // riga di comando con le virgolette; --background toglie la console e scrive il registro in un file
    static char cmd[32768];
    size_t k = (size_t)snprintf(cmd, sizeof(cmd), "\"%s\" --background", exe);
    // (Windows: la riga di comando di un processo di un altro utente non si legge senza privilegi di amministratore)
    if (token[0]) k += (size_t)snprintf(cmd + k, sizeof(cmd) - k, " --token \"%s\"", token);
    for (int i = 0; i < n && k < sizeof(cmd); i++) k += (size_t)snprintf(cmd + k, sizeof(cmd) - k, " \"%s\"", args[i]);
    HKEY h;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS ||
        RegSetValueExA(h, "SegVault Server", 0, REG_SZ, (const BYTE*)cmd, (DWORD)strlen(cmd) + 1) != ERROR_SUCCESS) {
        snprintf(out, outsz, "cannot write the Run key of this user\n");
        return 1;
    }
    RegCloseKey(h);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    bool started = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, NULL, NULL, &si, &pi) != 0;
    if (started) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    snprintf(out, outsz, "Installed: SegVault Server starts when you log in to Windows%s.\nCommand: %s\nLog: %s\\segvault-server.log\n"
             "Remove it with: segvault-server --uninstall-service\n", started ? " (and it is running now)" : "", cmd, abs_data);
    return 0;
#elif defined(__APPLE__)
    const char* home = getenv("HOME");
    if (!home) { snprintf(out, outsz, "HOME is not set\n"); return 1; }
    char dir[2048], plist[2300];
    snprintf(dir, sizeof(dir), "%s/Library/LaunchAgents", home);
    mkdir(dir, 0755);
    snprintf(plist, sizeof(plist), "%s/dev.segvault.server.plist", dir);
    FILE* f = sv_fopen_private(plist, "w");          // può contenere il token
    if (!f) { snprintf(out, outsz, "cannot write %s\n", plist); return 1; }
    if (chmod(plist, 0600)) {}
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>\n"
               "<key>Label</key><string>dev.segvault.server</string>\n<key>ProgramArguments</key><array>\n<string>");
    xml_put(f, exe);
    fputs("</string>\n", f);
    for (int i = 0; i < n; i++) { fputs("<string>", f); xml_put(f, args[i]); fputs("</string>\n", f); }
    fputs("</array>\n", f);
    fputs("<key>EnvironmentVariables</key><dict>", f);
    for (int i = 0; i < N_ENVS; i++) {
        const char* v = env_value(i, token, sv, sizeof(sv));
        if (v) { fprintf(f, "<key>%s</key><string>", ENVS[i].name); xml_put(f, v); fputs("</string>", f); }
    }
    fputs("</dict>\n", f);
    fputs("<key>RunAtLoad</key><true/>\n<key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n<key>StandardErrorPath</key><string>", f);
    xml_put(f, abs_data);
    fputs("/segvault-server.log</string>\n</dict></plist>\n", f);
    fclose(f);
    char c[2600];
    snprintf(c, sizeof(c), "launchctl unload '%s' 2>/dev/null; launchctl load -w '%s'", plist, plist);
    int r = system(c);
    snprintf(out, outsz, "Installed: %s\n%s\nRemove it with: segvault-server --uninstall-service\n", plist,
             r == 0 ? "Running now and at every login." : "launchctl load failed: it starts at the next login.");
    return 0;
#else
    const char* home = getenv("HOME");
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (!home && !xdg) { snprintf(out, outsz, "HOME is not set\n"); return 1; }
    const char* dry0 = getenv("SEGVAULT_SERVICE_DRYRUN");
    if (!(dry0 && dry0[0] == '1') && system("command -v systemctl >/dev/null 2>&1") != 0) { snprintf(out, outsz, "systemd not found (systemctl): start segvault-server from your session's autostart instead\n"); return 1; }
    char dir[2048], unit[2300];
    if (xdg && xdg[0]) snprintf(dir, sizeof(dir), "%s/systemd/user", xdg);
    else snprintf(dir, sizeof(dir), "%s/.config/systemd/user", home);
    char mk[2200];
    snprintf(mk, sizeof(mk), "mkdir -p '%s'", dir);
    if (system(mk) != 0) { snprintf(out, outsz, "cannot create %s\n", dir); return 1; }
    snprintf(unit, sizeof(unit), "%s/segvault.service", dir);
    FILE* f = sv_fopen_private(unit, "w");           // 0600: può contenere il token
    if (!f) { snprintf(out, outsz, "cannot write %s\n", unit); return 1; }
    if (chmod(unit, 0600)) {}                        // un'unità scritta da una versione precedente era 0644
    // systemd: argomenti tra virgolette, con "\" e "%" protetti
    fprintf(f, "[Unit]\nDescription=SegVault development server (web, PHP, MySQL protocol, mail)\nAfter=network.target\n\n"
               "[Service]\n");
    for (int i = 0; i < N_ENVS; i++) {
        const char* v = env_value(i, token, sv, sizeof(sv));
        if (v) { fprintf(f, "Environment=\"%s=", ENVS[i].name); unit_put(f, v, false); fputs("\"\n", f); }
    }
    fputs("ExecStart=\"", f);
    unit_put(f, exe, false);
    fputc('"', f);
    for (int i = 0; i < n; i++) {
        fputs(" \"", f);
        unit_put(f, args[i], true);
        fputc('"', f);
    }
    fprintf(f, "\nRestart=on-failure\nRestartSec=3\n\n[Install]\nWantedBy=default.target\n");
    fclose(f);
    // SEGVAULT_SERVICE_DRYRUN=1: solo il file dell'unità (prove), systemd non viene toccato
    const char* dry = getenv("SEGVAULT_SERVICE_DRYRUN");
    int r = dry && dry[0] == '1' ? 0 : system("systemctl --user daemon-reload && systemctl --user enable --now segvault.service >/dev/null 2>&1");
    snprintf(out, outsz, "Installed: %s\n%s\nStatus: systemctl --user status segvault   Log: journalctl --user -u segvault\n"
             "Remove it with: segvault-server --uninstall-service\n", unit,
             r == 0 ? "Running now and at every login (systemd user service)." : "systemctl --user enable failed: run it by hand.");
    return r == 0 ? 0 : 1;
#endif
}

int sv_service_uninstall(char* out, size_t outsz) {
#ifdef _WIN32
    HKEY h;
    LONG r = ERROR_FILE_NOT_FOUND;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        r = RegDeleteValueA(h, "SegVault Server");
        RegCloseKey(h);
    }
    snprintf(out, outsz, r == ERROR_SUCCESS ? "Removed: SegVault Server no longer starts at login (a running copy keeps running until you log out)\n"
                                            : "SegVault Server was not installed\n");
    return 0;
#elif defined(__APPLE__)
    const char* home = getenv("HOME");
    char plist[2300], c[2600];
    snprintf(plist, sizeof(plist), "%s/Library/LaunchAgents/dev.segvault.server.plist", home ? home : "");
    snprintf(c, sizeof(c), "launchctl unload -w '%s' 2>/dev/null", plist);
    if (system(c)) {}
    bool had = remove(plist) == 0;
    snprintf(out, outsz, had ? "Removed: %s\n" : "Not installed (%s)\n", plist);
    return 0;
#else
    const char* dry = getenv("SEGVAULT_SERVICE_DRYRUN");     // (come in sv_service_install)
    bool touch = !(dry && dry[0] == '1');
    if (touch && system("systemctl --user disable --now segvault.service >/dev/null 2>&1")) {}
    const char* home = getenv("HOME");
    const char* xdg = getenv("XDG_CONFIG_HOME");
    char unit[2300];
    if (xdg && xdg[0]) snprintf(unit, sizeof(unit), "%s/systemd/user/segvault.service", xdg);
    else snprintf(unit, sizeof(unit), "%s/.config/systemd/user/segvault.service", home ? home : "");
    bool had = remove(unit) == 0;
    if (touch && system("systemctl --user daemon-reload >/dev/null 2>&1")) {}
    snprintf(out, outsz, had ? "Removed and stopped: %s\n" : "Not installed (%s)\n", unit);
    return 0;
#endif
}

void sv_service_background(const char* log_path) {
#ifdef _WIN32
    FreeConsole();                                       // la finestra della console si chiude
    if (log_path && freopen(log_path, "a", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
    if (log_path && freopen(log_path, "a", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
#else
    (void)log_path;
#endif
}
