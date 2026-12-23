/*
SCOPO: prove di --install-service (service.c): l'unità systemd scritta, senza toccare systemd (SEGVAULT_SERVICE_DRYRUN=1)
       e in una cartella di prova (XDG_CONFIG_HOME). Solo Linux.
*/
#include "tests/harness.h"
#include "src/server/service.h"

#if defined(__linux__)
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_dir[256], g_unit[400], g_text[65536], g_out[8000], g_cwd[2048];

static int install(int argc, const char** argv) {
    char* av[64];
    for (int i = 0; i < argc; i++) av[i] = (char*)argv[i];
    remove(g_unit);
    g_text[0] = '\0';
    int r = sv_service_install(argc, av, g_out, sizeof(g_out));
    FILE* f = fopen(g_unit, "rb");
    if (f) { g_text[fread(g_text, 1, sizeof(g_text) - 1, f)] = '\0'; fclose(f); }
    return r;
}
#define INSTALL(...) install((int)(sizeof((const char*[]){ __VA_ARGS__ }) / sizeof(char*)), (const char*[]){ __VA_ARGS__ })

static bool has(const char* s) { return strstr(g_text, s) != NULL; }
// c'è s, con %s = la cartella da cui è partita la prova
static bool has_cwd(const char* fmt) {
    char b[2600];
    snprintf(b, sizeof(b), fmt, g_cwd);
    return has(b);
}

static void test_paths(void) {
    CHECK(INSTALL("--install-service", "-p", "8080", "--static", "www", "mydata") == 0, "install: %s", g_out);
    CHECK(has("\"-p\" \"8080\"") && !has("--install-service"), "options kept: %s", g_text);
    CHECK(has_cwd("\"--static\" \"%s/www\"") && has_cwd("\"%s/mydata\"\n"), "paths absolute: %s", g_text);
    struct stat st;
    CHECK(stat(g_unit, &st) == 0 && (st.st_mode & 0777) == 0600, "unit readable only by its owner");
    INSTALL("-q");
    CHECK(has_cwd("\"-q\" \"%s/data\"\n"), "no data directory given: ./data, absolute: %s", g_text);
    INSTALL("--site", "a=web", "--site", "b=http://127.0.0.1:3000", "--site", "c=5173", "--php", "auto", "--php-version", "8.3=bin/php-cgi", "/srv/d");
    CHECK(has_cwd("\"a=%s/web\"") && has("\"b=http://127.0.0.1:3000\"") && has("\"c=5173\""), "sites: %s", g_text);
    CHECK(has("\"--php\" \"auto\"") && has_cwd("\"8.3=%s/bin/php-cgi\"") && has("\"/srv/d\"\n"), "PHP: %s", g_text);
}

static void test_quoting(void) {
    INSTALL("--site-proc", "a=run \"$X\" 50% \\ end", "/srv/$d");
    CHECK(has("\"a=run \\\"$$X\\\" 50%% \\\\ end\"") && has("\"/srv/$$d\""), "ExecStart quoting: %s", g_text);
    INSTALL("--token", "a$b%c\nExecStart=x", "/srv/d");
    CHECK(has("Environment=\"SEGVAULT_TOKEN=a$b%%c\\nExecStart=x\"\n"), "Environment quoting: %s", g_text);
}

static void test_secrets(void) {
    INSTALL("--token", "s3cret", "/srv/d");
    CHECK(!has("--token") && has("Environment=\"SEGVAULT_TOKEN=s3cret\""), "token not on the command line: %s", g_text);
    setenv("SEGVAULT_TOKEN", "envtok", 1);
    setenv("SEGVAULT_REPLICA_PASSWORD", "rpw", 1);
    setenv("SEGVAULT_ROOT_PASSWORD_FILE", "secrets/root", 1);
    setenv("SEGVAULT_MAIL_RELAY_PASSWORD", "mpw", 1);
    setenv("SEGVAULT_PHP_DIR", "phps", 1);
    INSTALL("/srv/d");
    CHECK(has("\"SEGVAULT_MAIL_RELAY_PASSWORD=mpw\"") && has_cwd("\"SEGVAULT_PHP_DIR=%s/phps\""), "relay password, PHP folder: %s", g_text);
    CHECK(has("\"SEGVAULT_TOKEN=envtok\"") && has("\"SEGVAULT_REPLICA_PASSWORD=rpw\"") &&
          has_cwd("\"SEGVAULT_ROOT_PASSWORD_FILE=%s/secrets/root\""), "secrets from the environment: %s", g_text);
    unsetenv("SEGVAULT_TOKEN");
    unsetenv("SEGVAULT_MAIL_RELAY_PASSWORD");
    unsetenv("SEGVAULT_PHP_DIR");
    unsetenv("SEGVAULT_REPLICA_PASSWORD");
    unsetenv("SEGVAULT_ROOT_PASSWORD_FILE");
}

// ogni opzione con valore di main.c: il valore non deve diventare la cartella dati
static void test_every_option(void) {
    FILE* f = fopen("src/server/main.c", "rb");
    CHECK(f != NULL, "src/server/main.c (run from the repository root)");
    if (!f) return;
    char line[1024];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char opt[64];
        const char* p = strstr(line, "ARG(\"");
        if (!p || sscanf(p, "ARG(\"%*[^\"]\", \"%63[^\"]\")", opt) != 1) continue;
        n++;
        int r = INSTALL(opt, "a=1");
        if (!strcmp(opt, "--import")) { CHECK(r != 0, "%s refused", opt); continue; }
        if (!strcmp(opt, "--from-statement")) continue;       // (vale solo con --import)
        CHECK(r == 0 && has_cwd("\"%s/data\"\n"), "%s: its value taken for the data directory: %s", opt, g_text);
    }
    fclose(f);
    CHECK(n > 40, "options found in main.c: %d", n);
    INSTALL("--synchronous", "normal", "/srv/d");
    CHECK(has("\"--synchronous\" \"normal\" \"/srv/d\"\n"), "a word stays a word: %s", g_text);
    CHECK(INSTALL("--dump", "db", "f.sql") != 0 && !has("ExecStart"), "--dump refused");
}

static void test_uninstall(void) {
    INSTALL("/srv/d");
    CHECK(sv_service_uninstall(g_out, sizeof(g_out)) == 0 && strstr(g_out, "Removed") && access(g_unit, F_OK) != 0, "removed: %s", g_out);
    CHECK(sv_service_uninstall(g_out, sizeof(g_out)) == 0 && strstr(g_out, "Not installed"), "again: %s", g_out);
}

int main(void) {
    snprintf(g_dir, sizeof(g_dir), "/tmp/svservice-XXXXXX");
    if (!mkdtemp(g_dir) || !getcwd(g_cwd, sizeof(g_cwd))) return 1;
    snprintf(g_unit, sizeof(g_unit), "%s/systemd/user/segvault.service", g_dir);
    setenv("XDG_CONFIG_HOME", g_dir, 1);
    setenv("SEGVAULT_SERVICE_DRYRUN", "1", 1);
    static const char* const E[] = { "SEGVAULT_TOKEN", "SEGVAULT_TOKEN_FILE", "SEGVAULT_ROOT_PASSWORD", "SEGVAULT_ROOT_PASSWORD_FILE",
                                     "SEGVAULT_REPLICA_PASSWORD", "SEGVAULT_REPLICA_PASSWORD_FILE" };
    for (size_t i = 0; i < sizeof(E) / sizeof(E[0]); i++) unsetenv(E[i]);
    test_paths();
    test_quoting();
    test_secrets();
    test_every_option();
    test_uninstall();
    char p[400];
    snprintf(p, sizeof(p), "%s/systemd/user", g_dir); rmdir(p);
    snprintf(p, sizeof(p), "%s/systemd", g_dir); rmdir(p);
    rmdir(g_dir);
    return test_summary("service");
}
#else
int main(void) { return 0; }
#endif
