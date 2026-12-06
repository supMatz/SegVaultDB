// Modello del pannello dei siti (src/app/sites.c): elenco, creazione dai modelli offline (anche con database),
// versione di PHP, rimozione, server.ini che conserva le righe che non si toccano.
#include "src/bridge/db_api.h"
#include "src/app/sites.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "harness.h"

static void put(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static char* slurp(const char* path) {
    static char buf[65536];
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}
static bool exists(const char* path) { struct stat st; return stat(path, &st) == 0; }
static bool has_db(const char* name) {
    NameList* l = db_list_databases();
    bool f = false;
    for (int i = 0; l && i < l->count; i++) f |= !strcmp(l->names[i], name);
    db_namelist_free(l);
    return f;
}
static const SiteInfo* find(const SiteInfo* v, int n, const char* name) {
    for (int i = 0; i < n; i++) if (!strcmp(v[i].name, name)) return &v[i];
    return NULL;
}

static const char* INI0 = "# siti\r\nsite.shop=http://127.0.0.1:5173\r\nsite.ext=/tmp/x\r\nsite_php.ext=8.2\r\nsite_proc.shop=npm run dev\r\nfoo=bar\r\n";

int main(void) {
    test_enter_tmpdir();
    if (system("rm -rf db www && mkdir -p db www/blog www/app/public www/.hidden 'www/bad name'") != 0) return 1;
    if (!db_init("db")) return 1;
    char err[400];

    // ── elenco ──
    put("www/blog/.php-version", "8.3\n");
    put("www/blog/.env", "APP_NAME=x\nDB_DATABASE=blogdb\n");
    put("server.ini", INI0);
    SiteInfo* v = NULL;
    int n = sites_list("www", "server.ini", &v);
    CHECK(n == 4, "four sites listed: %d", n);
    if (n == 4) {
        CHECK(!strcmp(v[0].name, "app") && !strcmp(v[1].name, "blog") && !strcmp(v[2].name, "ext") && !strcmp(v[3].name, "shop"),
              "sorted by name: %s %s %s %s", v[0].name, v[1].name, v[2].name, v[3].name);
        CHECK(v[0].kind == SITE_FOLDER && v[0].has_public, "app is a folder with public/");
        CHECK(!strcmp(v[1].php, "8.3") && v[1].php_from == PHP_FROM_FILE && !strcmp(v[1].db, "blogdb") && v[1].has_env,
              "blog: .php-version and .env read (%s %d %s)", v[1].php, v[1].php_from, v[1].db);
        CHECK(v[2].kind == SITE_NAMED_FOLDER && !strcmp(v[2].target, "/tmp/x") && !strcmp(v[2].php, "8.2") && v[2].php_from == PHP_FROM_INI,
              "ext: named folder with site_php");
        CHECK(v[3].kind == SITE_PROXY && !strcmp(v[3].target, "http://127.0.0.1:5173") && !strcmp(v[3].proc, "npm run dev"),
              "shop: proxy with its process");
    }
    sites_free(v);
    CHECK(sites_list("missing", "missing.ini", &v) == 0, "nothing configured: empty list");
    sites_free(v);

    // ── nomi ──
    CHECK(site_name_ok("blog") && site_name_ok("my-app") && site_name_ok("a1"), "valid names");
    CHECK(!site_name_ok("") && !site_name_ok("-x") && !site_name_ok("x-") && !site_name_ok("Blog") && !site_name_ok("a_b") &&
          !site_name_ok("a.b") && !site_name_ok("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), "invalid names");

    // ── creazione ──
    SiteResult res;
    SiteRequest rq = { .tpl = TPL_STATIC, .name = "hello", .web_dir = "www", .ini_path = "server.ini", .php = "" };
    CHECK(site_create(&rq, &res, err, sizeof(err)), "static site: %s", err);
    char* t = slurp("www/hello/index.html");
    CHECK(t && strstr(t, "hello") && !res.needs_restart, "index.html with the name, no restart");
    rq = (SiteRequest){ .tpl = TPL_PHP, .name = "plain", .web_dir = "www", .ini_path = "server.ini", .php = "" };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && exists("www/plain/index.php") && !exists("www/plain/.env"), "PHP app: %s", err);
    rq = (SiteRequest){ .tpl = TPL_PHP, .name = "shop-two", .web_dir = "www", .ini_path = "server.ini", .php = "8.3",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3306 };
    CHECK(site_create(&rq, &res, err, sizeof(err)), "PHP app with a database: %s", err);
    CHECK(has_db("shop_two") && db_user_grant("shop_two", "shop_two", "*") == DB_PRIV_ALL && !strcmp(res.db, "shop_two") && res.env_written,
          "database and user shop_two with every privilege");
    t = slurp("www/shop-two/.env");
    CHECK(t && strstr(t, "DB_CONNECTION=mysql\n") && strstr(t, "DB_HOST=127.0.0.1\n") && strstr(t, "DB_PORT=3306\n") &&
          strstr(t, "DB_DATABASE=shop_two\n") && strstr(t, "DB_USERNAME=shop_two\n") && strstr(t, "DB_PASSWORD=pw-123456789012\n"), ".env: %s", t ? t : "");
    struct stat est;
    CHECK(stat("www/shop-two/.env", &est) == 0 && (est.st_mode & 077) == 0, ".env with the password is private (mode %o)", (unsigned)(est.st_mode & 0777));
    t = slurp("www/shop-two/.php-version");
    CHECK(t && !strncmp(t, "8.3", 3), "PHP version written");
    CHECK(db_login("shop_two", "pw-123456789012"), "the user logs in with the password of .env");

    if (system("mkdir -p ext1 && echo hi > ext1/index.html") != 0) return 1;
    rq = (SiteRequest){ .tpl = TPL_EXISTING, .name = "outside", .web_dir = "www", .ini_path = "server.ini", .folder = "ext1", .php = "" };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && res.needs_restart, "existing folder: %s", err);
    rq = (SiteRequest){ .tpl = TPL_DEVSERVER, .name = "vite", .web_dir = "www", .ini_path = "server.ini", .port = 5173,
                        .command = "npm run dev", .php = "" };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && res.needs_restart, "dev server: %s", err);
    t = slurp("server.ini");
    CHECK(t && strstr(t, "site.outside=ext1") && strstr(t, "site.vite=http://127.0.0.1:5173") && strstr(t, "site_proc.vite=npm run dev"),
          "lines added: %s", t ? t : "");
    CHECK(t && !strncmp(t, INI0, strlen(INI0)), "the other lines are untouched (CRLF, comment, foo=bar)");

    // ── Review Focus ──
    if (system("mkdir -p www/Taken") != 0) return 1;
    rq = (SiteRequest){ .tpl = TPL_STATIC, .name = "taken", .web_dir = "www", .ini_path = "server.ini", .php = "" };
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && !exists("www/taken/index.html") && !exists("www/Taken/index.html"),
          "a name used by a folder with other case is refused: %s", err);
    rq.name = "shop";
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && !exists("www/shop"), "a name of server.ini is refused: %s", err);
    QueryResult* qr = db_execute("CREATE DATABASE clash");
    db_result_free(qr);
    rq = (SiteRequest){ .tpl = TPL_PHP, .name = "clash", .web_dir = "www", .ini_path = "server.ini", .php = "",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3306 };
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && !exists("www/clash"), "existing database: refused and the folder removed: %s", err);
    CHECK(!db_login("clash", "pw-123456789012"), "no user left behind");
    CHECK(db_user_create("late", "other-pass", err, sizeof(err)), "user late made first: %s", err);
    rq = (SiteRequest){ .tpl = TPL_PHP, .name = "late", .web_dir = "www", .ini_path = "server.ini", .php = "8.3",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3306 };
    CHECK(!site_create(&rq, &res, err, sizeof(err)), "existing user: refused halfway (%s)", err);
    CHECK(!exists("www/late") && !has_db("late") && db_login("late", "other-pass"),
          "halfway failure undone: folder and database gone, the old user untouched");
    if (system("mkdir -p ext2 && printf 'DB_DATABASE=keep\\n' > ext2/.env") != 0) return 1;
    rq = (SiteRequest){ .tpl = TPL_EXISTING, .name = "keepenv", .web_dir = "www", .ini_path = "server.ini", .folder = "ext2", .php = "",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3306 };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && !res.env_written, "existing .env: created without writing it: %s", err);
    t = slurp("ext2/.env");
    CHECK(t && !strcmp(t, "DB_DATABASE=keep\n"), ".env untouched");
    rq = (SiteRequest){ .tpl = TPL_STATIC, .name = "deep", .web_dir = "a/b/c", .ini_path = "server.ini", .php = "" };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && exists("a/b/c/deep/index.html"), "missing web folder is created: %s", err);

    // ── versione di PHP e rimozione ──
    n = sites_list("www", "server.ini", &v);
    const SiteInfo* blog = find(v, n, "blog");
    const SiteInfo* ext = find(v, n, "ext");
    CHECK(blog && ext, "blog and ext listed");
    if (blog && ext) {
        CHECK(site_set_php("server.ini", blog, "8.4", err, sizeof(err)) && (t = slurp("www/blog/.php-version")) && !strncmp(t, "8.4", 3),
              "folder: .php-version rewritten");
        CHECK(site_set_php("server.ini", blog, "", err, sizeof(err)) && !exists("www/blog/.php-version"), "folder: default removes the file");
        CHECK(site_set_php("server.ini", ext, "8.1", err, sizeof(err)) && (t = slurp("server.ini")) && strstr(t, "site_php.ext=8.1") &&
              !strstr(t, "site_php.ext=8.2"), "server.ini: site_php rewritten");
        CHECK(!site_remove("server.ini", "blog", err, sizeof(err)) && exists("www/blog"), "a folder site cannot be removed (nothing deleted)");
    }
    sites_free(v);
    CHECK(site_remove("server.ini", "ext", err, sizeof(err)), "remove ext: %s", err);
    t = slurp("server.ini");
    CHECK(t && !strstr(t, "site.ext=") && !strstr(t, "site_php.ext=") && strstr(t, "# siti\r\n") && strstr(t, "foo=bar\r\n") &&
          strstr(t, "site.shop=http://127.0.0.1:5173\r\n"), "only ext's lines gone: %s", t ? t : "");
    CHECK(exists("/tmp") , "(sanity)");

    db_shutdown();
    if (g_fail) { printf("sites tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d sites checks passed\n", g_tests, g_tests);
    return 0;
}
