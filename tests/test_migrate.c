// Passaggio da XAMPP e Laragon (src/app/migrate.c): riconoscimento, siti, motivi per saltarli, server.ini, php.ini.
#include "src/app/migrate.h"
#include "src/app/sites.h"
#include "src/app/sql_import.h"
#include "src/bridge/db_api.h"
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "harness.h"

static void put(const char* path, const char* text) { FILE* f = fopen(path, "wb"); if (f) { fputs(text, f); fclose(f); } }
static char* slurp(const char* path) {
    static char buf[65536]; FILE* f = fopen(path, "rb"); if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); buf[n] = '\0'; return buf;
}
static const MigSite* site(const MigPlan* p, const char* name) {
    for (int i = 0; i < p->n; i++) if (!strcmp(p->sites[i].name, name)) return &p->sites[i];
    return NULL;
}

static const char* scalar(const char* sql) {
    static char buf[300];
    QueryResult* r = db_execute(sql);
    snprintf(buf, sizeof(buf), "%.290s", r && r->success && r->num_rows ? (r->rows[0].cells[0].is_null ? "NULL" : r->rows[0].cells[0].value) : r && !r->success ? r->error : "(none)");
    db_result_free(r);
    return buf;
}
static void run(const char* sql) {
    QueryResult* r = db_execute(sql);
    if (!r || !r->success) printf("setup failed: %s: %s\n", sql, r ? r->error : "?");
    db_result_free(r);
}
static int port_free(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t l = sizeof(a); int port = 0;
    if (bind(s, (struct sockaddr*)&a, sizeof(a)) == 0 && getsockname(s, (struct sockaddr*)&a, &l) == 0) port = ntohs(a.sin_port);
    close(s); return port;
}
static bool port_up(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bool ok = connect(s, (struct sockaddr*)&a, sizeof(a)) == 0; close(s); return ok;
}

// P4.13: un segvault-server fa da vecchio MySQL; i database copiati tornano uguali nel motore di questo processo
static void pull_databases(void) {
    if (system("rm -rf mysrc mydst && mkdir -p mysrc mydst") != 0) return;
    pid_t c = fork();
    if (c == 0) {                                   // il motore si apre una volta per processo: i dati di partenza in un figlio
        if (!db_init("mysrc")) _exit(1);
        run("CREATE DATABASE shop"); run("USE shop");
        run("CREATE TABLE cliente (id INT PRIMARY KEY AUTO_INCREMENT, nome VARCHAR(80) NOT NULL, note TEXT, foto BLOB, "
            "doppio INT GENERATED ALWAYS AS (id * 2) VIRTUAL)");
        run("INSERT INTO cliente (nome, note, foto) VALUES ('O''Brien', 'riga1\nriga2 \\ fine', X'00FF0A27'), ('Zoe', NULL, NULL)");
        run("CREATE VIEW nomi AS SELECT nome FROM cliente");
        run("CREATE TABLE log (msg VARCHAR(40))");
        run("CREATE TRIGGER t_ins AFTER INSERT ON cliente FOR EACH ROW INSERT INTO log VALUES (NEW.nome)");
        run("CREATE PROCEDURE conta() BEGIN SELECT COUNT(*) FROM cliente; END");
        run("CREATE DATABASE vecchio"); run("CREATE TABLE vecchio.x (a INT)");
        db_shutdown();
        _exit(0);
    }
    int ws = 0; waitpid(c, &ws, 0);
    CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "source data created");
    int port = port_free();
    char ps[16]; snprintf(ps, sizeof(ps), "%d", port);
    const char* srv = test_src("segvault-server");
    pid_t s = fork();
    if (s == 0) {
        if (!freopen("server.log", "w", stdout) || !freopen("server.log", "a", stderr)) _exit(1);
        execl(srv, srv, "--open", "--mysql-port", ps, "-p", "0", "mysrc", (char*)NULL);
        _exit(127);
    }
    for (int i = 0; i < 100 && !port_up(port); i++) usleep(100000);
    MigDbStats st; char err[512] = "";
    const char* skip[] = { "vecchio" };
    FILE* rep = fopen("report.txt", "w");
    bool ok = migrate_pull_databases(NULL, port, "root", "", skip, 1, "dump.sql", rep, &st, err, sizeof(err));
    if (rep) fclose(rep);
    kill(s, SIGTERM); waitpid(s, NULL, 0);
    CHECK(ok, "pull: %s\n%s", err, slurp("report.txt") ? slurp("report.txt") : "");
    CHECK(st.databases == 1 && st.tables == 2 && st.views == 1 && st.routines == 1 && st.triggers == 1 && st.rows == 2 && !st.failed,
          "stats db %d tab %d view %d rt %d trg %d rows %lld failed %d", st.databases, st.tables, st.views, st.routines, st.triggers, st.rows, st.failed);
    char* d = slurp("dump.sql");
    CHECK(d && strstr(d, "MySQL dump") && !strstr(d, "vecchio"), "dump header, skipped database left out");

    if (!db_init("mydst")) { CHECK(0, "open the target engine"); return; }
    SqlImportOptions o = { .force = true };
    SqlImportProgress pr = { 0 };
    CHECK(sql_import_file("dump.sql", &o, &pr) && !pr.errors, "import: %lld errors, %s", pr.errors, pr.error);
    CHECK(!strcmp(scalar("SELECT note FROM shop.cliente WHERE id = 1"), "riga1\nriga2 \\ fine"), "text kept: %s", scalar("SELECT note FROM shop.cliente WHERE id = 1"));
    CHECK(!strcmp(scalar("SELECT nome FROM shop.cliente WHERE id = 1"), "O'Brien"), "quote kept");
    CHECK(!strcmp(scalar("SELECT HEX(foto) FROM shop.cliente WHERE id = 1"), "00FF0A27"), "binary kept: %s", scalar("SELECT HEX(foto) FROM shop.cliente WHERE id = 1"));
    CHECK(!strcmp(scalar("SELECT note FROM shop.cliente WHERE id = 2"), "NULL"), "NULL kept");
    CHECK(!strcmp(scalar("SELECT doppio FROM shop.cliente WHERE id = 2"), "4"), "generated column recomputed: %s", scalar("SELECT doppio FROM shop.cliente WHERE id = 2"));
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM shop.nomi"), "2"), "view: %s", scalar("SELECT COUNT(*) FROM shop.nomi"));
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM shop.log"), "0"), "trigger did not fire during the copy: %s", scalar("SELECT COUNT(*) FROM shop.log"));
    run("INSERT INTO shop.cliente (nome) VALUES ('Nuovo')");
    CHECK(!strcmp(scalar("SELECT COUNT(*) FROM shop.log"), "1"), "trigger copied: %s", scalar("SELECT COUNT(*) FROM shop.log"));
    CHECK(!strcmp(scalar("SELECT id FROM shop.cliente WHERE nome = 'Nuovo'"), "3"), "auto increment continues");

    // accettazione contro un MySQL / MariaDB vero (job migrate della CI): SV_MIGRATE_MYSQL=porta:utente:password
    const char* ext = getenv("SV_MIGRATE_MYSQL");
    if (ext && ext[0]) {
        char u[64] = "", pw[64] = ""; int xp = 0;
        CHECK(sscanf(ext, "%d:%63[^:]:%63s", &xp, u, pw) >= 2, "SV_MIGRATE_MYSQL=port:user:password");
        const char* skip2[] = { "shop" };
        rep = fopen("report2.txt", "w");
        ok = migrate_pull_databases(NULL, xp, u, pw, skip2, 1, "dump2.sql", rep, &st, err, sizeof(err));
        if (rep) fclose(rep);
        CHECK(ok && !st.failed, "pull from %s: %s\n%s", ext, err, slurp("report2.txt") ? slurp("report2.txt") : "");
        SqlImportProgress p2 = { 0 };
        CHECK(sql_import_file("dump2.sql", &o, &p2) && !p2.errors, "import: %lld errors, %s", p2.errors, p2.error);
        CHECK(p2.rows == st.rows, "same row count: pulled %lld, imported %lld", st.rows, p2.rows);
        printf("real server: %d databases, %d tables, %d views, %d routines, %d triggers, %d events, %lld rows\n",
               st.databases, st.tables, st.views, st.routines, st.triggers, st.events, st.rows);
    }
    db_shutdown();
}

int main(void) {
    test_enter_tmpdir();
    if (system("rm -rf x lg tgt && mkdir -p x/htdocs/blog x/htdocs/shop x/htdocs/dashboard x/apache/conf/extra x/php "
               "lg/www/app lg/etc/apache2/sites-enabled lg/bin/php/php-8.3.1 tgt/ext") != 0) return 1;
    char err[400] = "";
    put("x/xampp-control.exe", "");
    put("x/apache/conf/extra/httpd-vhosts.conf",
        "<VirtualHost *:80>\n DocumentRoot \"C:/xampp/htdocs\"\n ServerName localhost\n</VirtualHost>\n"
        "<VirtualHost *:80>\n DocumentRoot \"C:/xampp/htdocs/shop\"\n ServerName shop.test\n</VirtualHost>\n");
    put("x/php/php.ini", "memory_limit=128M\nmemory_limit = 512M\nextension=php_mysqli.dll\n;extension=gd\nextension=\"intl\"\n");

    CHECK(migrate_detect("x") == MIG_XAMPP, "xampp detected");
    CHECK(migrate_detect("tgt") == MIG_NONE, "nothing in tgt");
    MigPlan p;
    CHECK(migrate_scan("x", NULL, NULL, &p, err, sizeof(err)), "scan xampp: %s", err);
    const MigSite* s = site(&p, "shop");
    CHECK(s && !s->skip && !strcmp(s->host, "shop.test"), "shop vhost remapped onto htdocs");
    CHECK(site(&p, "blog") && !site(&p, "blog")->skip, "blog folder found");
    CHECK(!site(&p, "dashboard"), "XAMPP's own folders left out");
    bool ml = false;
    for (int i = 0; i < p.nsettings; i++) ml |= !strcmp(p.settings[i].key, "memory_limit") && !strcmp(p.settings[i].value, "512M");
    CHECK(ml, "last memory_limit wins");
    CHECK(p.nextensions == 2, "two live extensions: %d", p.nextensions);

    put("server.ini", "foo=bar\r\n");
    int added = migrate_apply_sites(&p, "server.ini", err, sizeof(err));
    CHECK(added >= 2, "sites added: %d %s", added, err);
    SiteInfo* v = NULL;
    int n = sites_list("nowww", "server.ini", &v);
    CHECK(n == added, "sites_list sees them: %d", n);
    sites_free(v);
    MigPlan q;
    CHECK(migrate_scan("x", "nowww", "server.ini", &q, err, sizeof(err)) && site(&q, "blog") && site(&q, "blog")->skip,
          "second scan marks blog as already in SegVault");
    migrate_free(&q);

    put("tgt/php.ini", "; memory_limit = 64M\r\n;extension=mysqli\r\n");
    put("tgt/ext/php_mysqli.dll", "");
    int ch = migrate_apply_php_ini(&p, "tgt/php.ini", err, sizeof(err));
    char* t = slurp("tgt/php.ini");
    CHECK(ch > 0 && t && strstr(t, "memory_limit = 512M\r\n") && strstr(t, "\nextension=mysqli\r\n") && !strstr(t, "intl"),
          "php.ini: setting set, mysqli enabled, intl (no dll) skipped: %d\n%s", ch, t ? t : "");
    migrate_free(&p);

    put("lg/laragon.exe", "");
    put("lg/etc/apache2/sites-enabled/auto.app.test.conf",
        "define ROOT \"C:/laragon/www/app\"\ndefine SITE \"app.test\"\n<VirtualHost *:80>\n DocumentRoot \"${ROOT}\"\n ServerName ${SITE}\n</VirtualHost>\n");
    put("lg/bin/php/php-8.3.1/php.ini", "date.timezone=Europe/Rome\n");
    CHECK(migrate_detect("lg") == MIG_LARAGON, "laragon detected");
    CHECK(migrate_scan("lg", NULL, NULL, &p, err, sizeof(err)), "scan laragon: %s", err);
    s = site(&p, "app");
    CHECK(s && !s->skip && !strcmp(s->host, "app.test"), "laragon vhost with Define: %s", s ? s->host : "-");
    CHECK(p.nsettings == 1, "timezone read");
    migrate_free(&p);

    pull_databases();

    if (g_fail) return 1;
    printf("OK: %d/%d migrate checks passed\n", g_tests, g_tests);
    return 0;
}
