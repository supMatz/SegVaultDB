// Modello del pannello dei siti (src/app/sites.c): elenco, creazione dai modelli offline (anche con database),
// versione di PHP, rimozione, server.ini che conserva le righe che non si toccano.
#include "src/bridge/db_api.h"
#include "src/app/sites.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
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
    char url[256];
    sites_database_url(url, sizeof(url), "web", "a@b:c/d e%~", 3307, "webdb");
    CHECK(!strcmp(url, "mysql://web:a%40b%3Ac%2Fd%20e%25~@127.0.0.1:3307/webdb"), "DATABASE_URL percent-encodes the password: %s", url);
    rq = (SiteRequest){ .tpl = TPL_NEXTJS, .name = "nx", .web_dir = "www", .ini_path = "server.ini", .port = 0, .php = "" };
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && strstr(err, "Port") && !exists("www/nx"), "Next.js without a port: refused before npx: %s", err);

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

    // ── WordPress (archivio locale al posto del download: i test non vanno in rete) ──
    if (system("mkdir -p wpsrc/wordpress && printf '<?php echo 1;' > wpsrc/wordpress/index.php") != 0) return 1;
    put("wpsrc/wordpress/wp-config-sample.php",
        "<?php\ndefine( 'DB_NAME', 'database_name_here' );\ndefine( 'DB_USER', 'username_here' );\n"
        "define( 'DB_PASSWORD', 'password_here' );\ndefine( 'DB_HOST', 'localhost' );\n"
        "define( 'AUTH_KEY',         'put your unique phrase here' );\ndefine( 'SECURE_AUTH_KEY',  'put your unique phrase here' );\n"
        "define( 'LOGGED_IN_KEY',    'put your unique phrase here' );\ndefine( 'NONCE_KEY',        'put your unique phrase here' );\n"
        "define( 'AUTH_SALT',        'put your unique phrase here' );\ndefine( 'SECURE_AUTH_SALT', 'put your unique phrase here' );\n"
        "define( 'LOGGED_IN_SALT',   'put your unique phrase here' );\ndefine( 'NONCE_SALT',       'put your unique phrase here' );\n");
    if (system("tar -czf wp.tar.gz -C wpsrc wordpress && sha1sum wp.tar.gz | cut -c1-40 > wp.sha1") != 0) return 1;
    char sha[64] = "";
    t = slurp("wp.sha1");
    if (t) snprintf(sha, sizeof(sha), "%.40s", t);
    char salts[8 * 64 + 1];
    for (int i = 0; i < 8 * 64; i++) salts[i] = "abcdef0123456789"[(i * 7 + 3) % 16];
    salts[8 * 64] = '\0';
    char chunk2[65];                                      // la seconda chiave: i 64 caratteri dopo i primi 64
    memcpy(chunk2, salts + 64, 64);
    chunk2[64] = '\0';
    rq = (SiteRequest){ .tpl = TPL_WORDPRESS, .name = "press", .web_dir = "www", .ini_path = "server.ini", .php = "",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3307,
                        .archive = "wp.tar.gz", .archive_sha1 = sha, .salts = salts };
    CHECK(site_create(&rq, &res, err, sizeof(err)), "WordPress from the archive: %s", err);
    t = slurp("www/press/wp-config.php");
    CHECK(t && strstr(t, "'DB_NAME', 'press'") && strstr(t, "'DB_USER', 'press'") && strstr(t, "'DB_PASSWORD', 'pw-123456789012'") &&
          strstr(t, "'DB_HOST', '127.0.0.1:3307'") && !strstr(t, "put your unique phrase here") && strstr(t, chunk2),
          "wp-config.php written: %.300s", t ? t : "");
    CHECK(exists("www/press/index.php") && !exists("www/press/wordpress") && has_db("press") && !exists("www/press/.env"),
          "files at the root of the site, database made, no .env");
    n = sites_list("www", "server.ini", &v);
    const SiteInfo* pr = find(v, n, "press");
    CHECK(pr && !strcmp(pr->db, "press"), "the card shows the database of wp-config.php (%s)", pr ? pr->db : "-");
    sites_free(v);
    char badsha[64];
    snprintf(badsha, sizeof(badsha), "%s", sha);
    badsha[0] = badsha[0] == '0' ? '1' : '0';
    rq.name = "press-two";
    rq.archive_sha1 = badsha;
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && strstr(err, "SHA-1") && !exists("www/press-two") && !has_db("press_two"),
          "wrong checksum: refused, nothing left (%s)", err);

    // ── Laravel con un composer finto nel PATH ──
    if (system("mkdir -p fakebin") != 0) return 1;
    put("fakebin/composer",
        "#!/bin/sh\n[ \"$1\" = --version ] && { echo 'Composer version 2.8.0'; exit 0; }\n"
        "eval name=\\${$#}\nmkdir -p \"$name/public\" || exit 1\necho '<?php echo 1;' > \"$name/public/index.php\"\n"
        "printf 'APP_NAME=Laravel\\nDB_CONNECTION=sqlite\\n# DB_HOST=127.0.0.1\\n# DB_DATABASE=laravel\\nAPP_KEY=base64:x\\n' > \"$name/.env\"\n"
        "[ -n \"$FAKE_COMPOSER_FAIL\" ] && exit 3\nexit 0\n");
    if (system("chmod +x fakebin/composer") != 0) return 1;
    char oldpath[4096], np[5200], cwd[1024];
    snprintf(oldpath, sizeof(oldpath), "%s", getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
    if (!getcwd(cwd, sizeof(cwd))) return 1;
    setenv("PATH", "/nonexistent-dir", 1);
    CHECK(!sites_composer_available(), "no composer in the PATH");
    rq = (SiteRequest){ .tpl = TPL_LARAVEL, .name = "lara", .web_dir = "www", .ini_path = "server.ini", .php = "" };
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && strstr(err, "Composer") && !exists("www/lara"), "Laravel without composer: %s", err);
    snprintf(np, sizeof(np), "%s/fakebin:%s", cwd, oldpath);
    setenv("PATH", np, 1);
    CHECK(sites_composer_available(), "composer found");
    rq = (SiteRequest){ .tpl = TPL_LARAVEL, .name = "lara", .web_dir = "www", .ini_path = "server.ini", .php = "",
                        .make_db = true, .db_password = "pw-123456789012", .mysql_port = 3306 };
    CHECK(site_create(&rq, &res, err, sizeof(err)) && exists("www/lara/public/index.php"), "Laravel created: %s", err);
    t = slurp("www/lara/.env");
    CHECK(t && strstr(t, "APP_NAME=Laravel\n") && strstr(t, "APP_KEY=base64:x\n") && strstr(t, "DB_CONNECTION=mysql\n") &&
          strstr(t, "DB_DATABASE=lara\n") && strstr(t, "DB_PASSWORD=pw-123456789012\n") && !strstr(t, "sqlite") && !strstr(t, "# DB_HOST"),
          "Laravel .env merged: %s", t ? t : "");
    setenv("FAKE_COMPOSER_FAIL", "1", 1);
    rq.name = "lara-two";
    CHECK(!site_create(&rq, &res, err, sizeof(err)) && !exists("www/lara-two") && !has_db("lara_two"), "composer failing: nothing left (%s)", err);
    unsetenv("FAKE_COMPOSER_FAIL");
    setenv("PATH", oldpath, 1);

    // ── P4.22: porta MySQL cambiata, .env e wp-config.php dei siti aggiornati ──
    if (system("mkdir -p www/remote") != 0) return 1;
    put("www/remote/.env", "DB_HOST=db.example\r\nDB_PORT=3306\r\n");
    put("www/lara/keep.txt", "x");
    int nch = sites_update_mysql_port("www", "server.ini", 3306, 3310);
    t = slurp("www/lara/.env");
    CHECK(nch >= 1 && t && strstr(t, "DB_PORT=3310\n") && !strstr(t, "DB_PORT=3306") && strstr(t, "APP_KEY=base64:x\n") &&
          strstr(t, "DB_DATABASE=lara\n"), "Laravel .env follows the new port (%d files): %s", nch, t ? t : "");
    t = slurp("www/remote/.env");
    CHECK(t && !strcmp(t, "DB_HOST=db.example\r\nDB_PORT=3306\r\n"), "a remote DB_HOST is left alone: %s", t ? t : "");
    t = slurp("www/press/wp-config.php");
    CHECK(t && strstr(t, "'DB_HOST', '127.0.0.1:3307'"), "wp-config.php on another port is left alone");
    nch = sites_update_mysql_port("www", "server.ini", 3307, 3311);
    t = slurp("www/press/wp-config.php");
    CHECK(nch == 1 && t && strstr(t, "'DB_HOST', '127.0.0.1:3311'") && !strstr(t, "3307") && strstr(t, chunk2),
          "wp-config.php follows the new port (%d)", nch);
    CHECK(sites_update_mysql_port("www", "server.ini", 3311, 3311) == 0 && sites_update_mysql_port("www", "server.ini", 4000, 4001) == 0,
          "same port or a port no site uses: nothing rewritten");

    {   // Annulla dell'attesa (o del download di cloudflared): il processo figlio si ferma subito, non al tempo scaduto
        atomic_int cancel = 1;
        const char* sl[] = { "sleep", "10", NULL };
        uint64_t t0 = (uint64_t)time(NULL);
        db_set_thread_cancel(&cancel);
        int r = sites_run_wait(sl, NULL, NULL, 30);
        db_set_thread_cancel(NULL);
        CHECK(r == -1 && (uint64_t)time(NULL) - t0 < 3, "cancelled wait stops the child at once: r=%d", r);
    }

    {   // U5: la riga di SegVault nel file hosts si aggiunge una volta, si toglie solo lei; CRLF resta CRLF
        const char* h = "127.0.0.1 localhost\n::1 localhost";
        char* a = sites_hosts_edit(h, "blog", true);
        char* a2 = a ? sites_hosts_edit(a, "blog", true) : NULL;
        CHECK(a && !strcmp(a, "127.0.0.1 localhost\n::1 localhost\n127.0.0.1 blog.test # SegVault\n") && a2 && !strcmp(a, a2) &&
              sites_hosts_has(a, "blog") && !sites_hosts_has(a, "blo") && !sites_hosts_has(h, "blog"), "hosts: added once: %s", a ? a : "");
        char* r = a ? sites_hosts_edit(a, "blog", false) : NULL;
        CHECK(r && !strcmp(r, "127.0.0.1 localhost\n::1 localhost\n"), "hosts: removed: %s", r ? r : "");
        char* u = sites_hosts_edit("127.0.0.1 blog.test\r\n", "blog", true);
        CHECK(u && !strcmp(u, "127.0.0.1 blog.test\r\n127.0.0.1 blog.test # SegVault\r\n"), "hosts: CRLF kept, other lines untouched");
        free(a); free(a2); free(r); free(u);
        FILE* f = fopen("hosts", "w"); fputs(h, f); fclose(f);
        CHECK(sites_hosts_file_edit("hosts", "shop", true) && !sites_hosts_file_edit("hosts", "x y\n1.2.3.4 bank", true) &&
              !sites_hosts_file_edit("hosts", "Shop", true), "hosts file: valid name written, bad names refused");
        char* t2 = slurp("hosts");
        CHECK(t2 && sites_hosts_has(t2, "shop") && !strstr(t2, "bank"), "hosts file holds the line");
        CHECK(sites_hosts_file_edit("hosts", "shop", false), "hosts file: line removed");
        t2 = slurp("hosts");
        CHECK(t2 && !strcmp(t2, "127.0.0.1 localhost\n::1 localhost\n"), "hosts file back as before: %s", t2 ? t2 : "");
    }

    db_shutdown();
    if (g_fail) { printf("sites tests: %d of %d FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d sites checks passed\n", g_tests, g_tests);
    return 0;
}
