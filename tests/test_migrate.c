// Passaggio da XAMPP e Laragon (src/app/migrate.c): riconoscimento, siti, motivi per saltarli, server.ini, php.ini.
#include "src/app/migrate.h"
#include "src/app/sites.h"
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

    if (g_fail) return 1;
    printf("OK: %d/%d migrate checks passed\n", g_tests, g_tests);
    return 0;
}
