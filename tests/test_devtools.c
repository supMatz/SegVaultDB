// Strumenti di sviluppo (src/app/devtools.c): versione dalla prima riga di --version, gestore di pacchetti da
// os-release, comandi d'installazione, tabella delle pagine di download, ricerca nel PATH e prova di un programma vero.
#include "src/app/devtools.h"
#include "src/server/procs.h"
#include "src/app/assistant.h"
#include "src/server/json.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "harness.h"

// fastcgi.c non serve qui: PHP si prova con il percorso passato
static const char* g_php = "";
bool fcgi_find_php_cgi(char* out, size_t n) {
    if (!g_php[0]) return false;
    snprintf(out, n, "%s", g_php);
    return true;
}

static void put(const char* path, const char* text, int mode) {
    FILE* f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
    chmod(path, (mode_t)mode);
}

static bool ver_is(const char* line, const char* want) {
    char v[32];
    bool ok = devtools_parse_version(line, v, sizeof(v));
    if (!want) return !ok;
    return ok && !strcmp(v, want);
}

int main(void) {
    test_enter_tmpdir();

    // versioni
    CHECK(ver_is("PHP 8.3.6 (cgi-fcgi) (built: Apr 10 2024 14:42:22)", "8.3.6"), "php -v");
    CHECK(ver_is("v22.11.0\n", "22.11.0"), "node --version");
    CHECK(ver_is("git version 2.47.1\n", "2.47.1"), "git --version");
    CHECK(ver_is("Composer version 2.8.4 2024-12-11 11:57:47", "2.8.4"), "composer --version");
    CHECK(ver_is("1.96.0\n", "1.96.0"), "code --version");
    CHECK(ver_is("git version 2.45.2.windows.1", "2.45.2"), "the .windows suffix is not part of the version");
    CHECK(ver_is("x86_64 build 2024, release 3.1", "3.1"), "a number without a dot and the digits in x86_64 are skipped");
    CHECK(ver_is("no version here", NULL) && ver_is("", NULL) && ver_is("build 2024", NULL), "no version: false");
    char small[4];
    CHECK(devtools_parse_version("v22.11.0", small, sizeof(small)) && !strcmp(small, "22."), "truncated to the buffer: %s", small);

    // gestore di pacchetti
    CHECK(devtools_pkg_manager("NAME=\"Arch Linux\"\nID=arch\n") == PM_PACMAN, "arch");
    CHECK(devtools_pkg_manager("ID=ubuntu\nID_LIKE=debian\n") == PM_APT, "ubuntu");
    CHECK(devtools_pkg_manager("ID=linuxmint\nID_LIKE=\"ubuntu debian\"\n") == PM_APT, "mint by ID_LIKE");
    CHECK(devtools_pkg_manager("ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\n") == PM_DNF, "rocky");
    CHECK(devtools_pkg_manager("ID=fedora\n") == PM_DNF, "fedora");
    CHECK(devtools_pkg_manager("ID=\"opensuse-tumbleweed\"\nID_LIKE=\"opensuse suse\"\n") == PM_ZYPPER, "opensuse");
    CHECK(devtools_pkg_manager("ID=garuda\nID_LIKE=arch\n") == PM_PACMAN, "an arch derivative");
    CHECK(devtools_pkg_manager("ID=nixos\n") == PM_NONE && devtools_pkg_manager("") == PM_NONE && devtools_pkg_manager(NULL) == PM_NONE,
          "unknown distribution");
    CHECK(devtools_pkg_manager("ID=archlinuxarm\n") == PM_NONE, "a word inside another word does not count");
    CHECK(devtools_pkg_manager("PRETTY_NAME=\"Debian\"\nVERSION_ID=12\nID=debian\n") == PM_APT, "ID after other keys ending in ID");

    // comandi
    char cmd[200];
    CHECK(devtools_install_cmd(DT_COMPOSER, PM_APT, cmd, sizeof(cmd)) && !strcmp(cmd, "sudo apt install composer"), "%s", cmd);
    CHECK(devtools_install_cmd(DT_PHP, PM_PACMAN, cmd, sizeof(cmd)) && !strcmp(cmd, "sudo pacman -S --needed php-cgi"), "%s", cmd);
    CHECK(devtools_install_cmd(DT_NODE, PM_ZYPPER, cmd, sizeof(cmd)) && strstr(cmd, "sudo zypper install nodejs"), "%s", cmd);
    CHECK(devtools_install_cmd(DT_PHP, PM_DNF, cmd, sizeof(cmd)) && strstr(cmd, "php-mysqlnd"), "%s", cmd);
    CHECK(!devtools_install_cmd(DT_VSCODE, PM_APT, cmd, sizeof(cmd)) && !cmd[0], "VS Code is not in the Debian repositories");
    CHECK(!devtools_install_cmd(DT_GIT, PM_NONE, cmd, sizeof(cmd)) && !devtools_install_cmd(DT_COUNT, PM_APT, cmd, sizeof(cmd)),
          "no manager or no tool: false");

    // tabella
    for (int i = 0; i < DT_COUNT; i++) {
        const DevTool* t = devtools_get(i);
        CHECK(t && t->name && t->what && !strncmp(devtools_url(i), "https://", 8), "tool %d has a name and an https page", i);
        CHECK(i == DT_PHP || (t && t->exe), "tool %d has a command", i);
    }
    CHECK(!devtools_get(-1) && !devtools_get(DT_COUNT) && !strcmp(devtools_url(99), ""), "out of range");

    // PATH e prova di un programma finto
    char cwd[1024];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL, "cwd");
    mkdir("bin", 0700);
    put("bin/node", "#!/bin/sh\necho v21.7.3\n", 0700);
    put("bin/composer", "#!/bin/sh\necho 'Do not run Composer as root/super user!'\necho 'Composer version 2.7.1 2024-02-09'\n", 0700);
    put("bin/git", "#!/bin/sh\nexit 3\n", 0700);
    put("bin/code", "not executable", 0600);
    put("php-cgi", "#!/bin/sh\n[ \"$1\" = -v ] && echo 'PHP 8.4.2 (cgi-fcgi)'\n", 0700);
    char path[1200];
    snprintf(path, sizeof(path), "/nonexistent::%s/bin", cwd);
    char* old_path = strdup(getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
    setenv("PATH", path, 1);
    CHECK(devtools_in_path("node") && devtools_in_path("composer"), "found in PATH");
    CHECK(!devtools_in_path("code") && !devtools_in_path("ruby") && !devtools_in_path(""), "not executable or missing: not found");
    char v[32];
    CHECK(devtools_probe(DT_NODE, NULL, v, sizeof(v)) && !strcmp(v, "21.7.3"), "node probed: %s", v);
    CHECK(devtools_probe(DT_COMPOSER, NULL, v, sizeof(v)) && !strcmp(v, "2.7.1"), "composer: the warning line is skipped: %s", v);
    CHECK(!devtools_probe(DT_GIT, NULL, v, sizeof(v)) && !v[0], "a tool that fails without a version: not found");
    CHECK(!devtools_probe(DT_VSCODE, NULL, v, sizeof(v)), "no editor");
    char php[1100];
    snprintf(php, sizeof(php), "%s/php-cgi", cwd);
    CHECK(devtools_probe(DT_PHP, php, v, sizeof(v)) && !strcmp(v, "8.4.2"), "php-cgi given: %s", v);
    CHECK(!devtools_probe(DT_PHP, NULL, v, sizeof(v)), "no php-cgi anywhere");
    g_php = php;
    CHECK(devtools_probe(DT_PHP, NULL, v, sizeof(v)) && !strcmp(v, "8.4.2"), "php-cgi from the search: %s", v);
    CHECK(!devtools_open_in_editor("www"), "no editor: false");
    setenv("PATH", old_path, 1);                         // la pulizia della cartella usa rm
    free(old_path);

    char dir[1024];
    CHECK(devtools_exe_dir(dir, sizeof(dir)) && dir[0] == '/' && !strchr(dir + strlen(dir) - 1, '/'), "exe dir: %s", dir);
    char err[300];
    CHECK(!devtools_get_php(dir, NULL, err, sizeof(err)) && err[0], "Linux: no download, a hint: %s", err);
    CHECK(!devtools_get_php(dir, "8.3", err, sizeof(err)) && err[0], "Linux: no versioned download either");

    // releases.json di windows.php.net (ridotto): il compilatore cambia con la versione, ts e x86 non servono
    static const char REL[] =
        "{\"8.3\":{\"version\":\"8.3.37\","
        "\"ts-vs16-x64\":{\"zip\":{\"path\":\"php-8.3.37-Win32-vs16-x64.zip\",\"sha256\":\"1111111111111111111111111111111111111111111111111111111111111111\"}},"
        "\"nts-vs16-x86\":{\"zip\":{\"path\":\"php-8.3.37-nts-Win32-vs16-x86.zip\",\"sha256\":\"2222222222222222222222222222222222222222222222222222222222222222\"}},"
        "\"nts-vs16-x64\":{\"mtime\":\"x\",\"zip\":{\"path\":\"php-8.3.37-nts-Win32-vs16-x64.zip\",\"size\":\"31MB\",\"sha256\":\"ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789\"}}},"
        "\"8.4\":{\"version\":\"8.4.28\",\"nts-vs17-x64\":{\"zip\":{\"path\":\"php-8.4.28-nts-Win32-vs17-x64.zip\",\"sha256\":\"4444444444444444444444444444444444444444444444444444444444444444\"}}},"
        "\"8.5\":{\"version\":\"8.5.1\",\"nts-vs17-x64\":{\"zip\":{\"path\":\"../../evil.zip\",\"sha256\":\"5555555555555555555555555555555555555555555555555555555555555555\"}}},"
        "\"8.6\":{\"version\":\"8.6.0\",\"nts-vs18-x64\":{\"zip\":{\"path\":\"php-8.6.0-nts-Win32-vs18-x64.zip\",\"sha256\":\"66\"}}}}";
    char zip[128], sha[65], full[24];
    CHECK(devtools_php_release(REL, strlen(REL), "8.3", zip, sizeof(zip), sha, full, sizeof(full)) &&
          !strcmp(zip, "php-8.3.37-nts-Win32-vs16-x64.zip") && !strcmp(full, "8.3.37") &&
          !strcmp(sha, "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789"), "8.3: nts x64 vs16, hash in lowercase: %s %s", zip, sha);
    CHECK(devtools_php_release(REL, strlen(REL), "8.4", zip, sizeof(zip), sha, full, sizeof(full)) &&
          !strcmp(zip, "php-8.4.28-nts-Win32-vs17-x64.zip") && !strcmp(full, "8.4.28"), "8.4: vs17 %s", zip);
    CHECK(!devtools_php_release(REL, strlen(REL), "8.5", zip, sizeof(zip), sha, full, sizeof(full)) && !zip[0] && !sha[0],
          "a path that leaves the folder is refused");
    CHECK(!devtools_php_release(REL, strlen(REL), "8.6", zip, sizeof(zip), sha, full, sizeof(full)), "a short hash is refused");
    CHECK(!devtools_php_release(REL, strlen(REL), "7.0", zip, sizeof(zip), sha, full, sizeof(full)), "a missing version");
    CHECK(!devtools_php_release("<html>302</html>", 16, "8.4", zip, sizeof(zip), sha, full, sizeof(full)), "not JSON (a redirect page)");
    CHECK(!devtools_php_release(REL, strlen(REL), "8.4", zip, 10, sha, full, sizeof(full)), "a name that does not fit is refused");

    // releases/latest di cloudflare/cloudflared (ridotto): asset giusto, digest sha256, solo indirizzi del progetto
    static const char CF[] =
        "{\"tag_name\":\"2026.12.2\",\"assets\":["
        "{\"name\":\"cloudflared-linux-arm64\",\"browser_download_url\":\"https://github.com/cloudflare/cloudflared/releases/download/2026.12.2/cloudflared-linux-arm64\",\"digest\":\"sha256:1111111111111111111111111111111111111111111111111111111111111111\"},"
        "{\"name\":\"cloudflared-linux-amd64\",\"browser_download_url\":\"https://github.com/cloudflare/cloudflared/releases/download/2026.12.2/cloudflared-linux-amd64\",\"digest\":\"sha256:ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789\"},"
        "{\"name\":\"cloudflared-windows-amd64.exe\",\"browser_download_url\":\"https://evil.example/cloudflared.exe\",\"digest\":\"sha256:2222222222222222222222222222222222222222222222222222222222222222\"},"
        "{\"name\":\"cloudflared-darwin-amd64.tgz\",\"browser_download_url\":\"https://github.com/cloudflare/cloudflared/releases/download/2026.12.2/x;rm\",\"digest\":\"sha256:3333333333333333333333333333333333333333333333333333333333333333\"},"
        "{\"name\":\"cloudflared-fips-linux-amd64\",\"browser_download_url\":\"https://github.com/cloudflare/cloudflared/releases/download/2026.12.2/cloudflared-fips-linux-amd64\",\"digest\":\"md5:44\"}]}";
    char cu[400];
    CHECK(devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-linux-amd64", cu, sizeof(cu), sha) &&
          !strcmp(cu, "https://github.com/cloudflare/cloudflared/releases/download/2026.12.2/cloudflared-linux-amd64") &&
          !strcmp(sha, "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789"), "cloudflared amd64: %s %s", cu, sha);
    CHECK(devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-linux-arm64", cu, sizeof(cu), sha) && !strncmp(sha, "1111", 4), "arm64");
    CHECK(!devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-windows-amd64.exe", cu, sizeof(cu), sha) && !cu[0] && !sha[0], "another host is refused");
    CHECK(!devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-darwin-amd64.tgz", cu, sizeof(cu), sha), "shell characters are refused");
    CHECK(!devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-fips-linux-amd64", cu, sizeof(cu), sha), "no sha256 digest");
    CHECK(!devtools_cloudflared_asset(CF, strlen(CF), "cloudflared-linux-amd64", cu, 20, sha), "an address that does not fit is refused");
    CHECK(!devtools_cloudflared_asset("{\"message\":\"API rate limit exceeded\"}", 38, "cloudflared-linux-amd64", cu, sizeof(cu), sha), "rate limited");

    // U9: l'aggiornamento di SegVault confronta il tag dell'ultima release con la versione in uso
    CHECK(devtools_version_cmp("v2.10.0", "2.9.9") > 0 && devtools_version_cmp("2.1.0", "v2.1.0") == 0 &&
          devtools_version_cmp("v2.1.0", "2.1.1") < 0 && devtools_version_cmp("v3", "2.99.99") > 0, "version compare");
    char tg[32];
    CHECK(devtools_release_tag("{\"tag_name\":\"v2.2.0\",\"assets\":[]}", 33, tg, sizeof(tg)) && !strcmp(tg, "v2.2.0"), "tag: %s", tg);
    CHECK(!devtools_release_tag("{\"tag_name\":\"v2;rm\"}", 20, tg, sizeof(tg)) && !tg[0], "a tag with other characters is refused");
    CHECK(!devtools_release_tag("{\"tag_name\":\"v.\"}", 17, tg, sizeof(tg)), "a tag without digits is refused");
    CHECK(!devtools_release_tag("{\"message\":\"Not Found\"}", 23, tg, sizeof(tg)), "no release");

    // la copia scaricata dall'app si trova anche senza PATH
    char xdg[1100], loc[1200], cf[1200];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL, "cwd");
    snprintf(xdg, sizeof(xdg), "%s/xdg", cwd);
    char* save_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
    unsetenv("SEGVAULT_CLOUDFLARED");
    setenv("XDG_DATA_HOME", xdg, 1);
    setenv("PATH", "/nonexistent", 1);
    sv_cloudflared_local(loc, sizeof(loc));
    CHECK(!strcmp(loc + strlen(cwd), "/xdg/segvault/cloudflared"), "local path: %s", loc);
    CHECK(!sv_cloudflared_find(cf, sizeof(cf)) && !cf[0], "not downloaded yet");
    mkdir("xdg", 0700); mkdir("xdg/segvault", 0700);
    put("xdg/segvault/cloudflared", "#!/bin/sh\n", 0755);
    CHECK(sv_cloudflared_find(cf, sizeof(cf)) && !strcmp(cf, loc), "downloaded copy found: %s", cf);
    if (save_path) { setenv("PATH", save_path, 1); free(save_path); }
    unsetenv("XDG_DATA_HOME");

    // SHA-256 di un file e un download alterato
    put("dl.zip", "abc", 0644);
    char hex[65];
    CHECK(devtools_file_sha256("dl.zip", hex) && !strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256(abc) = %s", hex);
    CHECK(!devtools_file_sha256("missing.zip", hex) && !hex[0], "a missing file");
    CHECK(devtools_verify_file("dl.zip", "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD", err, sizeof(err)), "the published hash matches (any case)");
    struct stat st;
    CHECK(stat("dl.zip", &st) == 0, "a good download stays");
    put("dl.zip", "abd", 0644);                          // una lettera cambiata
    CHECK(!devtools_verify_file("dl.zip", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", err, sizeof(err)) &&
          strstr(err, "tampered"), "a tampered download is refused: %s", err);
    CHECK(stat("dl.zip", &st) != 0, "and deleted, so it is never extracted");
    put("dl.zip", "abc", 0644);
    CHECK(!devtools_verify_file("dl.zip", "", err, sizeof(err)) && stat("dl.zip", &st) != 0, "no hash: refused too");

    // AP4: assistente SQL (richiesta, risposta, chiamata con un curl finto)
    {
        char* rq = assistant_request_json(ASSIST_CLAUDE, NULL, "shop", "CREATE TABLE `t` (\n  `a` int\n);\n", "SELECT \"x\"\nFROM t", "Quanti \"ordini\"?");
        JsonVal* j = rq ? json_parse(rq, strlen(rq), err, sizeof(err)) : NULL;
        const JsonVal* m = j ? json_get(j, "model") : NULL;
        const JsonVal* sy = j ? json_get(j, "system") : NULL;
        const JsonVal* mx = j ? json_get(j, "max_tokens") : NULL;
        const JsonVal* ms = j ? json_get(j, "messages") : NULL;
        const JsonVal* ct = ms && ms->count == 1 ? json_get(&ms->items[0], "content") : NULL;
        CHECK(m && !strcmp(m->str, "claude-opus-5-5") && mx && mx->type == JSON_NUMBER, "request: default model and max_tokens");
        CHECK(sy && strstr(sy->str, "`shop`") && strstr(sy->str, "CREATE TABLE `t` (\n  `a` int"), "request: schema in system");
        CHECK(ct && strstr(ct->str, "SELECT \"x\"\nFROM t") && strstr(ct->str, "Quanti \"ordini\"?"), "request: statement and question escaped");
        CHECK(j && !json_get(j, "temperature") && !json_get(j, "thinking"), "request: no sampling or thinking fields");
        json_free(j); free(rq);
        rq = assistant_request_json(ASSIST_CLAUDE, "claude-sonnet-5-5", "", NULL, NULL, "q");
        CHECK(rq && strstr(rq, "\"claude-sonnet-5-5\"") && strstr(rq, "(no tables)") && !strstr(rq, "Statement in the editor"), "request: model override, no schema, no stmt");
        free(rq);

        const char* ok = "{\"content\":[{\"type\":\"thinking\",\"thinking\":\"secret plan\"},"
                         "{\"type\":\"text\",\"text\":\"Conta gli ordini.\\nUn indice aiuta.\\n\\n```sql\\nSELECT COUNT(*)\\n  FROM ordini;\\n```\\nFatto.\"}],"
                         "\"stop_reason\":\"end_turn\"}";
        char* out = assistant_parse_reply(ok, strlen(ok), err, sizeof(err));
        CHECK(out && !strcmp(out, "-- Conta gli ordini.\n-- Un indice aiuta.\n\nSELECT COUNT(*)\n  FROM ordini;\n-- Fatto."), "reply: text as comments, sql as is: [%s]", out ? out : err);
        CHECK(out && !strstr(out, "secret"), "reply: thinking ignored");
        free(out);
        const char* bad[] = { "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"invalid x-api-key\"}}",
                              "{\"content\":[],\"stop_reason\":\"refusal\"}", "{\"content\":[]}", "<html>", "" };
        const char* want[] = { "invalid x-api-key", "declined", "no text", "not JSON", "not JSON" };
        for (int i = 0; i < 5; i++) {
            out = assistant_parse_reply(bad[i], strlen(bad[i]), err, sizeof(err));
            CHECK(!out && strstr(err, want[i]), "reply error %d: %s", i, err);
            free(out);
        }

        char cwd2[1024], p2[1200], tmpd[1200];
        CHECK(getcwd(cwd2, sizeof(cwd2)) != NULL, "cwd");
        mkdir("ab", 0700); mkdir("atmp", 0700);
        put("ab/curl", "#!/bin/sh\necho \"$@\" > argv.txt\n"
                       "while [ $# -gt 0 ]; do case \"$1\" in -o) out=$2; shift;; -K) cp \"$2\" cfg.txt; shift;;"
                       " --data-binary) cp \"${2#@}\" body.txt; shift;; */models) m=1;; esac; shift; done\n"
                       "if [ -n \"$m\" ]; then cat models.json > \"$out\"; else cat reply.json > \"$out\"; fi\n", 0700);
        put("reply.json", ok, 0600);
        snprintf(p2, sizeof(p2), "%s/ab:/usr/bin:/bin", cwd2);
        snprintf(tmpd, sizeof(tmpd), "%s/atmp", cwd2);
        char* sp = strdup(getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
        setenv("PATH", p2, 1); setenv("TMPDIR", tmpd, 1);
        setenv("ANTHROPIC_API_KEY", "sk-test-\"key", 1); setenv("ANTHROPIC_BASE_URL", "http://127.0.0.1:9/", 1);
        out = assistant_ask(NULL, "shop", "CREATE TABLE t (a int);\n", "", "Quanti?", err, sizeof(err));
        CHECK(out && strstr(out, "SELECT COUNT(*)"), "ask: answer through curl: %s", out ? "ok" : err);
        free(out);
        size_t n = 0;
        FILE* f = fopen("argv.txt", "rb"); char av[2000] = ""; if (f) { n = fread(av, 1, sizeof(av) - 1, f); av[n] = 0; fclose(f); }
        CHECK(strstr(av, "http://127.0.0.1:9/v1/messages") && !strstr(av, "sk-test"), "ask: url joined, key not in argv: %s", av);
        f = fopen("cfg.txt", "rb"); char cf2[2000] = ""; if (f) { n = fread(cf2, 1, sizeof(cf2) - 1, f); cf2[n] = 0; fclose(f); }
        CHECK(strstr(cf2, "header = \"x-api-key: sk-test-\\\"key\"") && strstr(cf2, "anthropic-version: 2026-10-21"), "ask: key in the -K file, quoted: %s", cf2);
        f = fopen("body.txt", "rb"); char bd[4000] = ""; if (f) { n = fread(bd, 1, sizeof(bd) - 1, f); bd[n] = 0; fclose(f); }
        CHECK(strstr(bd, "CREATE TABLE t (a int)") && strstr(bd, "\"fallbacks\":\"default\""), "ask: body sent");
        DIR* d = opendir("atmp"); int left = 0; struct dirent* e;
        while (d && (e = readdir(d))) if (e->d_name[0] != '.') left++;
        if (d) closedir(d);
        CHECK(left == 0, "ask: temp files removed (%d left)", left);
        put("reply.json", "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}", 0600);
        out = assistant_ask(NULL, "shop", "", "", "q", err, sizeof(err));
        CHECK(!out && strstr(err, "Overloaded"), "ask: API error shown: %s", err);
        unsetenv("ANTHROPIC_API_KEY");
        put("ab/ant", "#!/bin/sh\necho tok-123\n", 0700);
        put("reply.json", ok, 0600);
        out = assistant_ask(NULL, "shop", "", "", "q", err, sizeof(err));
        f = fopen("cfg.txt", "rb"); cf2[0] = 0; if (f) { n = fread(cf2, 1, sizeof(cf2) - 1, f); cf2[n] = 0; fclose(f); }
        CHECK(out && strstr(cf2, "Authorization: Bearer tok-123") && !strstr(cf2, "x-api-key"), "ask: ant login token: %s", cf2);
        free(out);
        put("ab/ant", "#!/bin/sh\nexit 1\n", 0700);
        out = assistant_ask(NULL, "shop", "", "", "q", err, sizeof(err));
        CHECK(!out && strstr(err, "ant auth login"), "ask: no login: %s", err);
        // compatibile OpenAI (Ollama, LM Studio, colibri…): niente chiamate vere, curl finto
        rq = assistant_request_json(ASSIST_OPENAI, "qwen4:35b", "shop", "CREATE TABLE t (a int);\n", NULL, "q?");
        CHECK(rq && strstr(rq, "\"model\":\"qwen4:35b\"") && strstr(rq, "\"role\":\"system\"") && strstr(rq, "\"stream\":false")
              && !strstr(rq, "max_tokens") && !strstr(rq, "fallbacks"), "openai request: %s", rq ? rq : "null");
        free(rq);
        const char* oa = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"<think>hmm segreto</think>\\nConta.\\n```sql\\nSELECT 1;\\n```\"},\"finish_reason\":\"stop\"}]}";
        out = assistant_parse_reply(oa, strlen(oa), err, sizeof(err));
        CHECK(out && !strcmp(out, "-- Conta.\nSELECT 1;"), "openai reply, think skipped: [%s]", out ? out : err);
        free(out);
        const char* ob[] = { "{\"error\":\"model 'x' not found\"}", "{\"choices\":[{\"message\":{\"content\":\"\"},\"finish_reason\":\"content_filter\"}]}" };
        const char* ow[] = { "model 'x' not found", "declined" };
        for (int i = 0; i < 2; i++) {
            out = assistant_parse_reply(ob[i], strlen(ob[i]), err, sizeof(err));
            CHECK(!out && strstr(err, ow[i]), "openai error %d: %s", i, err);
            free(out);
        }
        put("reply.json", oa, 0600);
        AssistConfig oc = { ASSIST_OPENAI, "http://127.0.0.1:9/v1/", "qwen4:35b", NULL };
        remove("cfg.txt");
        out = assistant_ask(&oc, "shop", "", "", "q", err, sizeof(err));
        f = fopen("argv.txt", "rb"); av[0] = 0; if (f) { n = fread(av, 1, sizeof(av) - 1, f); av[n] = 0; fclose(f); }
        f = fopen("cfg.txt", "rb"); cf2[0] = 0; if (f) { n = fread(cf2, 1, sizeof(cf2) - 1, f); cf2[n] = 0; fclose(f); }
        CHECK(out && strstr(av, "http://127.0.0.1:9/v1/chat/completions") && !strstr(cf2, "Authorization") && !strstr(cf2, "anthropic"),
              "openai ask, no key: %s | %s", av, cf2);
        free(out);
        oc.key = "sk-local";
        out = assistant_ask(&oc, "shop", "", "", "q", err, sizeof(err));
        f = fopen("cfg.txt", "rb"); cf2[0] = 0; if (f) { n = fread(cf2, 1, sizeof(cf2) - 1, f); cf2[n] = 0; fclose(f); }
        CHECK(out && strstr(cf2, "Authorization: Bearer sk-local"), "openai ask, bearer key: %s", cf2);
        free(out);
        // colibri: indirizzo senza /v1 e nome del modello sbagliato -> /v1 aggiunto, l'errore elenca i modelli
        AssistConfig hc = { ASSIST_OPENAI, "http://127.0.0.1:8000", "Qwen4-35b-A3b", NULL };
        put("reply.json", "{\"error\":{\"message\":\"The model `Qwen4-35b-A3b` does not exist.\"}}", 0600);
        put("models.json", "{\"object\":\"list\",\"data\":[{\"id\":\"qwen4-35b-a3b-colibri\"},{\"id\":\"other\"}]}", 0600);
        out = assistant_ask(&hc, "shop", "", "", "q", err, sizeof(err));
        f = fopen("argv.txt", "rb"); av[0] = 0; if (f) { n = fread(av, 1, sizeof(av) - 1, f); av[n] = 0; fclose(f); }
        CHECK(!out && strstr(err, "does not exist") && strstr(err, "Models on this server: qwen4-35b-a3b-colibri, other")
              && strstr(av, "http://127.0.0.1:8000/v1/models"), "unknown model lists the server's models: %s | %s", err, av);
        put("reply.json", oa, 0600);
        out = assistant_ask(&hc, "shop", "", "", "q", err, sizeof(err));
        f = fopen("argv.txt", "rb"); av[0] = 0; if (f) { n = fread(av, 1, sizeof(av) - 1, f); av[n] = 0; fclose(f); }
        CHECK(out && strstr(av, "http://127.0.0.1:8000/v1/chat/completions"), "host:port gets /v1: %s", av);
        free(out);
        oc.model = "";
        out = assistant_ask(&oc, "shop", "", "", "q", err, sizeof(err));
        CHECK(!out && strstr(err, "Settings"), "openai ask, no model: %s", err);
        setenv("SEGVAULT_ASSIST_MODEL", "env-model", 1);   // AS1: dalle impostazioni nessun ripiego sull'ambiente
        AssistConfig cc = { ASSIST_CLAUDE, "http://127.0.0.1:9", "", "k" };
        out = assistant_ask(&cc, "shop", "", "", "q", err, sizeof(err));
        CHECK(!out && strstr(err, "Settings"), "claude ask from settings, no model: %s", err);
        unsetenv("SEGVAULT_ASSIST_MODEL");
        // AS2: chat a più turni con il contesto della finestra
        const char* turns[] = { "Cosa fa la query?", "Conta le righe.", "E per \"shop\"?" };
        rq = assistant_chat_json(ASSIST_CLAUDE, "m", "Editor:\nSELECT 1;\n", turns, 3);
        CHECK(rq && strstr(rq, "Editor:\\nSELECT 1;") && strstr(rq, "\"messages\":[{\"role\":\"user\",\"content\":\"Cosa fa")
              && strstr(rq, "{\"role\":\"assistant\",\"content\":\"Conta le righe.\"}") && strstr(rq, "E per \\\"shop"), "chat json: %s", rq ? rq : "null");
        free(rq);
        put("reply.json", oa, 0600);
        oc.model = "qwen4:35b";
        out = assistant_chat(&oc, "Designer: tables orders, items\nServer: http on 8080\n", turns, 3, err, sizeof(err));
        CHECK(out && !strcmp(out, "Conta.\n```sql\nSELECT 1;\n```"), "chat reply as plain text: [%s]", out ? out : err);
        free(out);
        f = fopen("body.txt", "rb"); bd[0] = 0; if (f) { n = fread(bd, 1, sizeof(bd) - 1, f); bd[n] = 0; fclose(f); }
        CHECK(strstr(bd, "Designer: tables orders") && strstr(bd, "http on 8080") && strstr(bd, "\"role\":\"system\"")
              && strstr(bd, "Conta le righe.") && !strstr(bd, "sk-local"), "chat body: context, three turns, no key");
        out = assistant_chat(&oc, "", turns, 2, err, sizeof(err));
        CHECK(!out && err[0], "chat: last turn must be a question");
        setenv("ANTHROPIC_API_KEY", "sk-test-chat", 1);
        put("reply.json", ok, 0600);
        out = assistant_chat(NULL, "ctx", turns, 3, err, sizeof(err));
        CHECK(out && strstr(out, "```sql"), "chat via claude: [%s]", out ? out : err);
        free(out);
        f = fopen("body.txt", "rb"); bd[0] = 0; if (f) { n = fread(bd, 1, sizeof(bd) - 1, f); bd[n] = 0; fclose(f); }
        CHECK(bd[0] && !strstr(bd, "sk-test-chat"), "chat via claude: no key in the body");
        char* sq = assistant_sql_block("Ecco:\n```python\nx=1\n```\npoi\n```sql\nSELECT 2;\n```\n");
        CHECK(sq && !strcmp(sq, "SELECT 2;\n"), "sql block after a python block: [%s]", sq ? sq : "null");
        free(sq);
        sq = assistant_sql_block("```\nSELECT 3;\n```"); CHECK(sq && !strcmp(sq, "SELECT 3;\n"), "sql block without language"); free(sq);
        CHECK(!assistant_sql_block("no code") && !assistant_sql_block("```sql\nSELECT"), "no sql block, unclosed block");
        unsetenv("ANTHROPIC_API_KEY");
        d = opendir("atmp"); left = 0;
        while (d && (e = readdir(d))) if (e->d_name[0] != '.') left++;
        if (d) closedir(d);
        CHECK(left == 0, "openai ask: temp files removed (%d left)", left);
        setenv("PATH", sp, 1); free(sp);
        unsetenv("TMPDIR"); unsetenv("ANTHROPIC_BASE_URL");
    }

    if (g_fail) { printf("devtools tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d devtools checks passed\n", g_tests, g_tests);
    return 0;
}
