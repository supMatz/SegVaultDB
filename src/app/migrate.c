// P4.13: passaggio da XAMPP / Laragon / UniServerZ (vedi migrate.h)
#include "migrate.h"
#include "sites.h"
#include "../platform_compat.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static bool is_dir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static bool is_file(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }

// copia che non tronca in silenzio: false (e "") se non ci sta
static bool copy(char* out, size_t on, const char* s) {
    size_t n = strlen(s);
    if (n >= on) { out[0] = '\0'; return false; }
    memcpy(out, s, n + 1);
    return true;
}

static char* read_all(const char* path) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > (64L << 20)) { fclose(f); return NULL; }
    rewind(f);
    char* b = malloc((size_t)sz + 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    if (b) b[sz] = '\0';
    fclose(f);
    return b;
}

static void path_join(char* out, size_t n, const char* a, const char* b) {
    size_t al = strlen(a);
    bool sep = al && (a[al - 1] == '/' || a[al - 1] == '\\');
    snprintf(out, n, "%s%s%s", a, sep ? "" : "/", b);
}

const char* migrate_kind_name(MigKind k) {
    switch (k) {
        case MIG_XAMPP: return "XAMPP";
        case MIG_LARAGON: return "Laragon";
        case MIG_UNISERVER: return "UniServerZ";
        default: return "none";
    }
}

static bool has(const char* root, const char* rel) { char p[1200]; path_join(p, sizeof(p), root, rel); return is_dir(p) || is_file(p); }

MigKind migrate_detect(const char* root) {
    if (!root || !is_dir(root)) return MIG_NONE;
    if (has(root, "htdocs") && (has(root, "apache") || has(root, "xampp-control.exe") || has(root, "lampp") || has(root, "etc/httpd.conf"))) return MIG_XAMPP;
    if (has(root, "www") && has(root, "etc/apache2")) return MIG_LARAGON;
    if (has(root, "www") && has(root, "core/apache2")) return MIG_UNISERVER;
    if (has(root, "www") && (has(root, "laragon.exe") || has(root, "bin/php"))) return MIG_LARAGON;
    return MIG_NONE;
}

int migrate_find(char out[][1024], int max) {
    static const char* const C[] = {
#ifdef _WIN32
        "C:\\xampp", "D:\\xampp", "C:\\laragon", "D:\\laragon", "C:\\UniServerZ", "D:\\UniServerZ",
#else
        "/opt/lampp", "/Applications/XAMPP/xamppfiles",
#endif
    };
    int n = 0;
    for (size_t i = 0; i < sizeof(C) / sizeof(C[0]) && n < max; i++)
        if (migrate_detect(C[i]) != MIG_NONE) copy(out[n++], 1024, C[i]);
    return n;
}

// ── piano ──

static void trim(char* s) {
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    size_t k = strspn(s, " \t");
    if (k) memmove(s, s + k, n - k + 1);
}

static void unquote(char* s) {
    size_t n = strlen(s);
    if (n >= 2 && (s[0] == '"' || s[0] == '\'') && s[n - 1] == s[0]) { memmove(s, s + 1, n - 2); s[n - 2] = '\0'; }
}

static void slashes(char* s) { for (; *s; s++) if (*s == '\\') *s = '/'; }

static bool same_path(const char* a, const char* b) {
    char x[1100], y[1100];
    copy(x, sizeof(x), a); copy(y, sizeof(y), b);
    slashes(x); slashes(y);
    size_t xl = strlen(x), yl = strlen(y);
    while (xl > 1 && x[xl - 1] == '/') x[--xl] = '\0';
    while (yl > 1 && y[yl - 1] == '/') y[--yl] = '\0';
#ifdef _WIN32
    return !strcasecmp(x, y);
#else
    return !strcmp(x, y);
#endif
}

// nome di SegVault dal ServerName o dalla cartella: minuscole, suffissi locali tolti, il resto a '-'
static void make_name(const char* in, char* out, size_t on) {
    char s[256];
    copy(s, sizeof(s), in);
    for (char* c = s; *c; c++) *c = (char)tolower((unsigned char)*c);
    static const char* const SUF[] = { ".localhost", ".local", ".test", ".dev", ".lan", ".home", ".loc" };
    size_t n = strlen(s);
    for (size_t i = 0; i < sizeof(SUF) / sizeof(SUF[0]); i++) {
        size_t k = strlen(SUF[i]);
        if (n > k && !strcmp(s + n - k, SUF[i])) { s[n - k] = '\0'; break; }
    }
    if (!strncmp(s, "www.", 4)) memmove(s, s + 4, strlen(s + 4) + 1);
    size_t o = 0;
    for (const char* c = s; *c && o + 1 < on && o < 63; c++) {
        char ch = isalnum((unsigned char)*c) ? *c : '-';
        if (ch == '-' && (o == 0 || out[o - 1] == '-')) continue;
        out[o++] = ch;
    }
    while (o && out[o - 1] == '-') o--;
    out[o] = '\0';
}

static MigSite* add_site(MigPlan* p) {
    MigSite* v = realloc(p->sites, (size_t)(p->n + 1) * sizeof(MigSite));
    if (!v) return NULL;
    p->sites = v;
    MigSite* s = &v[p->n++];
    memset(s, 0, sizeof(*s));
    return s;
}

// DocumentRoot del file di configurazione -> cartella su questo disco: ${VAR} iniziale = la radice, e un percorso
// che non c'è ma passa per htdocs/www si riporta sulla cartella web trovata (installazione copiata o spostata)
static void map_path(const MigPlan* p, const char* raw, char* out, size_t on) {
    char s[1100];
    copy(s, sizeof(s), raw);
    unquote(s);
    slashes(s);
    if (s[0] == '$' && s[1] == '{') {                // UniServerZ: ${US_ROOTF_WWW}, ${US_ROOTF}
        const char* e = strchr(s, '}');
        bool www = e && e - s >= 6 && !strncmp(e - 4, "_WWW", 4);
        snprintf(out, on, "%s%s", www ? p->docroot : p->root, e ? e + 1 : "");
    } else copy(out, on, s);
    if (is_dir(out)) return;
    const char* base = strrchr(p->docroot, '/');
    char probe[80];
    snprintf(probe, sizeof(probe), "/%s/", base ? base + 1 : "htdocs");
    const char* t = strstr(s, probe);
    if (t) { char m[1200]; path_join(m, sizeof(m), p->docroot, t + strlen(probe)); copy(out, on, m); }
    else {
        size_t pl = strlen(probe) - 1, sl = strlen(s);
        if (sl >= pl && !strncmp(s + sl - pl, probe, pl)) copy(out, on, p->docroot);
    }
}

static bool keyword(const char* l, const char* kw, const char** rest) {
    size_t k = strlen(kw);
    if (strncasecmp(l, kw, k) || (l[k] && !isspace((unsigned char)l[k]) && l[k] != '>')) return false;
    *rest = l + k;
    return true;
}

// ${NOME} delle righe Define del file; quelli che non si conoscono restano (map_path)
static void expand(const char* in, char (*dn)[48], char (*dv)[512], int nd, char* out, size_t on) {
    size_t o = 0;
    while (*in && o + 1 < on) {
        if (in[0] == '$' && in[1] == '{') {
            const char* e = strchr(in, '}');
            int hit = -1;
            for (int i = 0; e && i < nd && hit < 0; i++)
                if ((size_t)(e - in - 2) == strlen(dn[i]) && !strncmp(in + 2, dn[i], strlen(dn[i]))) hit = i;
            if (hit >= 0) {
                for (const char* c = dv[hit]; *c && o + 1 < on; c++) out[o++] = *c;
                in = e + 1;
                continue;
            }
        }
        out[o++] = *in++;
    }
    out[o] = '\0';
}

// blocchi <VirtualHost> di un file di Apache
static bool parse_vhosts(MigPlan* p, const char* file) {
    char* txt = read_all(file);
    if (!txt) return true;
    bool in = false;
    char host[256] = "", root[1100] = "";
    char dn[16][48], dv[16][512];                 // Define NOME valore (Laragon: ROOT e SITE)
    int nd = 0;
    for (char* l = txt; l && *l; ) {
        char* nl = strchr(l, '\n');
        if (nl) *nl = '\0';
        char line[1200];
        copy(line, sizeof(line), l);
        trim(line);
        const char* r;
        if (line[0] == '#') ;
        else if (keyword(line, "Define", &r) && nd < 16) {
            char t[600];
            copy(t, sizeof(t), r);
            trim(t);
            size_t k = strcspn(t, " \t");
            if (k && k < sizeof(dn[0]) && t[k]) {
                memcpy(dn[nd], t, k); dn[nd][k] = '\0';
                char* val = t + k;
                trim(val); unquote(val);
                if (copy(dv[nd], sizeof(dv[nd]), val)) nd++;
            }
        }
        else if (keyword(line, "<VirtualHost", &r)) { in = true; host[0] = root[0] = '\0'; }
        else if (in && keyword(line, "ServerName", &r)) { expand(r, dn, dv, nd, host, sizeof(host)); trim(host); unquote(host); host[strcspn(host, ": \t")] = '\0'; }
        else if (in && keyword(line, "DocumentRoot", &r)) { expand(r, dn, dv, nd, root, sizeof(root)); trim(root); }
        else if (in && keyword(line, "</VirtualHost", &r)) {
            in = false;
            if (host[0] && root[0]) {
                MigSite* s = add_site(p);
                if (!s) { free(txt); return false; }
                copy(s->host, sizeof(s->host), host);
                make_name(host, s->name, sizeof(s->name));
                map_path(p, root, s->folder, sizeof(s->folder));
            }
        }
        l = nl ? nl + 1 : NULL;
    }
    free(txt);
    return true;
}

static int str_cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

// nomi delle voci di una cartella (ordinati), con un suffisso facoltativo; da liberare con free_names
static int list_names(const char* dir, const char* suffix, bool dirs, char*** out) {
    *out = NULL;
    DIR* d = opendir(dir);
    if (!d) return 0;
    int n = 0, cap = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t l = strlen(e->d_name), sl = suffix ? strlen(suffix) : 0;
        if (sl && (l <= sl || strcasecmp(e->d_name + l - sl, suffix))) continue;
        char full[1400];
        path_join(full, sizeof(full), dir, e->d_name);
        if (dirs ? !is_dir(full) : !is_file(full)) continue;
        if (n == cap) {
            char** v = realloc(*out, (size_t)(cap = cap ? cap * 2 : 16) * sizeof(char*));
            if (!v) break;
            *out = v;
        }
        if (!((*out)[n] = strdup(e->d_name))) break;
        n++;
    }
    closedir(d);
    if (n) qsort(*out, (size_t)n, sizeof(char*), str_cmp);
    return n;
}

static void free_names(char** v, int n) { for (int i = 0; i < n; i++) free(v[i]); free(v); }

// ── php.ini ──

static const char* const INI_KEYS[] = {
    "memory_limit", "upload_max_filesize", "post_max_size", "max_execution_time", "max_input_time", "max_input_vars",
    "display_errors", "error_reporting", "date.timezone", "short_open_tag", "default_charset", "session.gc_maxlifetime",
};

// "key = value ; commento" -> key, value (false per commenti, sezioni e righe senza '=')
static bool ini_line(const char* l, char* key, size_t kn, char* val, size_t vn) {
    char s[1200];
    copy(s, sizeof(s), l);
    trim(s);
    if (!s[0] || s[0] == ';' || s[0] == '[' || s[0] == '#') return false;
    char* eq = strchr(s, '=');
    if (!eq) return false;
    *eq = '\0';
    if (strlen(s) >= kn) return false;
    memcpy(key, s, strlen(s) + 1);
    trim(key);
    char* v = eq + 1;
    bool q = false;
    for (char* c = v; *c; c++) {
        if (*c == '"') q = !q;
        else if (*c == ';' && !q) { *c = '\0'; break; }
    }
    if (strlen(v) >= vn) v[vn - 1] = '\0';
    memcpy(val, v, strlen(v) + 1);
    trim(val);
    return key[0] != '\0';
}

// php_curl.dll, "curl", curl.so -> curl
static void ext_name(const char* v, char* out, size_t on) {
    char s[160];
    copy(s, sizeof(s), v);
    unquote(s);
    slashes(s);
    const char* b = strrchr(s, '/');
    b = b ? b + 1 : s;
    if (!strncmp(b, "php_", 4)) b += 4;
    size_t n = strlen(b);
    if (n >= on) n = on - 1;
    memcpy(out, b, n);
    out[n] = '\0';
    if (n > 4 && !strcasecmp(out + n - 4, ".dll")) out[n - 4] = '\0';
    else if (n > 3 && !strcasecmp(out + n - 3, ".so")) out[n - 3] = '\0';
}

static void read_php_ini(MigPlan* p) {
    char* txt = p->php_ini[0] ? read_all(p->php_ini) : NULL;
    for (char* l = txt; l && *l; ) {
        char* nl = strchr(l, '\n');
        if (nl) *nl = '\0';
        char key[64], val[200];
        if (ini_line(l, key, sizeof(key), val, sizeof(val))) {
            if (!strcmp(key, "extension") && p->nextensions < 32) {
                char e[32];
                ext_name(val, e, sizeof(e));
                bool dup = !e[0];
                for (int i = 0; i < p->nextensions && !dup; i++) dup = !strcmp(p->extensions[i], e);
                if (!dup) copy(p->extensions[p->nextensions++], 32, e);
            }
            for (size_t i = 0; i < sizeof(INI_KEYS) / sizeof(INI_KEYS[0]); i++) {
                if (strcmp(key, INI_KEYS[i])) continue;
                int at = -1;
                for (int j = 0; j < p->nsettings; j++) if (!strcmp(p->settings[j].key, key)) at = j;   // l'ultima vince
                if (at < 0 && p->nsettings < 16) at = p->nsettings++;
                if (at >= 0) {
                    copy(p->settings[at].key, sizeof(p->settings[at].key), key);
                    copy(p->settings[at].value, sizeof(p->settings[at].value), val);
                }
            }
        }
        l = nl ? nl + 1 : NULL;
    }
    free(txt);
}

// ── lettura ──

static const char* const XAMPP_OWN[] = { "dashboard", "img", "webalizer", "xampp", "forbidden", "restricted", "cgi-bin" };

// ultima sottocartella di dir che comincia con prefix, con dentro file: php.ini -> out
static bool newest_ini(const char* dir, const char* prefix, const char* file, char* out, size_t on) {
    char** v;
    int n = list_names(dir, NULL, true, &v);
    bool ok = false;
    for (int i = n - 1; i >= 0 && !ok; i--) {
        if (strncasecmp(v[i], prefix, strlen(prefix))) continue;
        char sub[1200], f[1300];
        path_join(sub, sizeof(sub), dir, v[i]);
        path_join(f, sizeof(f), sub, file);
        if (is_file(f)) { copy(out, on, f); ok = true; }
    }
    free_names(v, n);
    return ok;
}

static void first_file(const MigPlan* p, const char* const* rel, int n, char* out, size_t on) {
    out[0] = '\0';
    for (int i = 0; i < n && !out[0]; i++) {
        char f[1200];
        path_join(f, sizeof(f), p->root, rel[i]);
        if (is_file(f)) copy(out, on, f);
    }
}

static void mark(MigSite* s, const char* why) { s->skip = true; copy(s->why, sizeof(s->why), why); }

bool migrate_scan(const char* root, const char* existing_web_dir, const char* existing_ini, MigPlan* p, char* err, size_t en) {
    memset(p, 0, sizeof(*p));
    p->kind = migrate_detect(root);
    if (p->kind == MIG_NONE) { snprintf(err, en, "no XAMPP, Laragon or UniServerZ in %s", root); return false; }
    copy(p->root, sizeof(p->root), root);
    slashes(p->root);
    size_t rl = strlen(p->root);
    while (rl > 1 && p->root[rl - 1] == '/') p->root[--rl] = '\0';
    path_join(p->docroot, sizeof(p->docroot), p->root, p->kind == MIG_XAMPP ? "htdocs" : "www");

    // virtual host
    if (p->kind == MIG_LARAGON) {
        char dir[1200], **v;
        path_join(dir, sizeof(dir), p->root, "etc/apache2/sites-enabled");
        int n = list_names(dir, ".conf", false, &v);
        for (int i = 0; i < n; i++) {
            char f[1400];
            path_join(f, sizeof(f), dir, v[i]);
            if (!parse_vhosts(p, f)) { free_names(v, n); snprintf(err, en, "out of memory"); return false; }
        }
        free_names(v, n);
    } else {
        static const char* const XV[] = { "apache/conf/extra/httpd-vhosts.conf", "etc/extra/httpd-vhosts.conf" };
        static const char* const UV[] = { "core/apache2/conf/extra/httpd-vhosts.conf" };
        char f[1100];
        if (p->kind == MIG_XAMPP) first_file(p, XV, 2, f, sizeof(f)); else first_file(p, UV, 1, f, sizeof(f));
        if (f[0] && !parse_vhosts(p, f)) { snprintf(err, en, "out of memory"); return false; }
    }
    int nv = p->n;

    // sottocartelle della cartella web
    char** v;
    int n = list_names(p->docroot, NULL, true, &v);
    for (int i = 0; i < n; i++) {
        bool own = false;
        for (size_t k = 0; p->kind == MIG_XAMPP && k < sizeof(XAMPP_OWN) / sizeof(XAMPP_OWN[0]); k++) own |= !strcasecmp(v[i], XAMPP_OWN[k]);
        if (own) continue;
        MigSite* s = add_site(p);
        if (!s) { free_names(v, n); snprintf(err, en, "out of memory"); return false; }
        make_name(v[i], s->name, sizeof(s->name));
        path_join(s->folder, sizeof(s->folder), p->docroot, v[i]);
    }
    free_names(v, n);

    // php.ini
    if (p->kind == MIG_XAMPP) {
        static const char* const XI[] = { "php/php.ini", "etc/php.ini" };
        first_file(p, XI, 2, p->php_ini, sizeof(p->php_ini));
    } else {
        char dir[1200];
        path_join(dir, sizeof(dir), p->root, p->kind == MIG_LARAGON ? "bin/php" : "core");
        if (!newest_ini(dir, "php", "php.ini", p->php_ini, sizeof(p->php_ini)))
            newest_ini(dir, "php", "php_production.ini", p->php_ini, sizeof(p->php_ini));
    }
    read_php_ini(p);

    // che cosa resta fuori
    SiteInfo* have = NULL;
    int nh = (existing_web_dir || existing_ini) ? sites_list(existing_web_dir, existing_ini, &have) : 0;
    if (nh < 0) nh = 0;
    for (int i = 0; i < p->n; i++) {
        MigSite* s = &p->sites[i];
        if (!site_name_ok(s->name)) { mark(s, "name not usable"); continue; }
        if (!is_dir(s->folder)) { mark(s, "folder not found"); continue; }
        if (i < nv && same_path(s->folder, p->docroot)) { mark(s, "the web folder itself"); continue; }
        for (int j = 0; j < i && !s->skip; j++) {
            if (j < nv && i >= nv && same_path(p->sites[j].folder, s->folder)) mark(s, "already a virtual host");
            else if (!strcmp(p->sites[j].name, s->name)) mark(s, "same name as another site");
        }
        for (int j = 0; j < nh && !s->skip; j++) {
            if (!strcmp(have[j].name, s->name)) mark(s, same_path(have[j].target, s->folder) ? "already in SegVault" : "name already used in SegVault");
        }
    }
    sites_free(have);
    return true;
}

// ── applicazione ──

int migrate_apply_sites(const MigPlan* p, const char* ini_path, char* err, size_t en) {
    int n = 0;
    for (int i = 0; i < p->n; i++) n += !p->sites[i].skip;
    if (!n) return 0;
    char (*keys)[80] = calloc((size_t)n, sizeof(*keys));
    const char** k = calloc((size_t)n, sizeof(char*));
    const char** v = calloc((size_t)n, sizeof(char*));
    if (!keys || !k || !v) { free(keys); free(k); free(v); snprintf(err, en, "out of memory"); return -1; }
    int m = 0;
    for (int i = 0; i < p->n; i++) {
        if (p->sites[i].skip) continue;
        snprintf(keys[m], sizeof(keys[m]), "site.%s", p->sites[i].name);
        k[m] = keys[m];
        v[m++] = p->sites[i].folder;
    }
    bool ok = ini_set_keys(ini_path, k, v, m, err, en);
    free(keys); free(k); free(v);
    return ok ? m : -1;
}

// la riga è "key =" (anche commentata con ';')? commented dice se lo è
static bool line_is_key(const char* l, size_t len, const char* key, bool* commented) {
    size_t i = 0;
    while (i < len && (l[i] == ' ' || l[i] == '\t')) i++;
    *commented = i < len && l[i] == ';';
    if (*commented) { i++; while (i < len && (l[i] == ' ' || l[i] == '\t')) i++; }
    size_t k = strlen(key);
    if (i + k > len || strncmp(l + i, key, k)) return false;
    i += k;
    while (i < len && (l[i] == ' ' || l[i] == '\t')) i++;
    return i < len && l[i] == '=';
}

static bool ext_present(const char* ext_dir, const char* name) {
    char f[1300], g[80];
    snprintf(g, sizeof(g), "php_%s.dll", name);
    path_join(f, sizeof(f), ext_dir, g);
    if (is_file(f)) return true;
    snprintf(g, sizeof(g), "%s.so", name);
    path_join(f, sizeof(f), ext_dir, g);
    return is_file(f);
}

int migrate_apply_php_ini(const MigPlan* p, const char* target_ini, char* err, size_t en) {
    char* txt = read_all(target_ini);
    if (!txt) { snprintf(err, en, "cannot read %s", target_ini); return -1; }
    bool crlf = strstr(txt, "\r\n") != NULL;
    const char* nlstr = crlf ? "\r\n" : "\n";
    // righe
    int nl = 1;
    for (const char* c = txt; *c; c++) nl += *c == '\n';
    const char** ls = calloc((size_t)nl, sizeof(char*));
    size_t* ll = calloc((size_t)nl, sizeof(size_t));
    char** rep = calloc((size_t)nl, sizeof(char*));
    if (!ls || !ll || !rep) { free(ls); free(ll); free(rep); free(txt); snprintf(err, en, "out of memory"); return -1; }
    int n = 0;
    for (const char* l = txt; *l; ) {
        const char* e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) : strlen(l);
        ls[n] = l; ll[n] = len && l[len - 1] == '\r' ? len - 1 : len; n++;
        l = e ? e + 1 : l + len;
    }
    char tail[4096] = "";
    int changed = 0;
    for (int s = 0; s < p->nsettings; s++) {
        const MigSetting* st = &p->settings[s];
        char want[256];
        snprintf(want, sizeof(want), "%s = %s", st->key, st->value);
        int live = -1, comm = -1;
        for (int i = 0; i < n; i++) {
            bool c;
            if (!line_is_key(ls[i], ll[i], st->key, &c)) continue;
            if (!c) live = i; else if (comm < 0) comm = i;
        }
        int at = live >= 0 ? live : comm;
        if (at >= 0) {
            char k[64], v[200], cur[1200];
            snprintf(cur, sizeof(cur), "%.*s", (int)ll[at], ls[at]);
            if (live >= 0 && ini_line(cur, k, sizeof(k), v, sizeof(v)) && !strcmp(v, st->value)) continue;   // già così
            free(rep[at]);
            rep[at] = strdup(want);
        } else {
            size_t t = strlen(tail);
            snprintf(tail + t, sizeof(tail) - t, "%s%s", want, nlstr);
        }
        changed++;
    }
    char ext_dir[1200], dir[1100];
    copy(dir, sizeof(dir), target_ini);
    slashes(dir);
    char* sl = strrchr(dir, '/');
    if (sl) *sl = '\0'; else snprintf(dir, sizeof(dir), ".");
    path_join(ext_dir, sizeof(ext_dir), dir, "ext");
    for (int x = 0; x < p->nextensions; x++) {
        const char* name = p->extensions[x];
        if (!ext_present(ext_dir, name)) continue;            // non c'è in questo PHP (o PHP di sistema)
        int live = -1, comm = -1;
        for (int i = 0; i < n && live < 0; i++) {
            bool c;
            if (!line_is_key(ls[i], ll[i], "extension", &c)) continue;
            char cur[1200], k[64], v[200], e[32];
            snprintf(cur, sizeof(cur), "%.*s", (int)ll[i], ls[i]);
            char* t = cur + strspn(cur, " \t;");
            if (!ini_line(t, k, sizeof(k), v, sizeof(v))) continue;
            ext_name(v, e, sizeof(e));
            if (strcmp(e, name)) continue;
            if (!c) live = i; else if (comm < 0) comm = i;
        }
        if (live >= 0) continue;
        char want[96];
        snprintf(want, sizeof(want), "extension=%s", name);
        if (comm >= 0) { free(rep[comm]); rep[comm] = strdup(want); }
        else { size_t t = strlen(tail); snprintf(tail + t, sizeof(tail) - t, "%s%s", want, nlstr); }
        changed++;
    }
    int rc = changed;
    if (changed) {
        char tmp[1200];
        snprintf(tmp, sizeof(tmp), "%s.tmp", target_ini);
        FILE* f = fopen(tmp, "wb" SV_FE);
        if (!f) rc = -1;
        for (int i = 0; f && i < n; i++) {
            if (rep[i]) fputs(rep[i], f); else fwrite(ls[i], 1, ll[i], f);
            fputs(nlstr, f);
        }
        if (f && tail[0]) fprintf(f, "%s; imported from %s by SegVault%s%s", nlstr, migrate_kind_name(p->kind), nlstr, tail);
        if (f && !sv_fclose_replace(f, tmp, target_ini)) rc = -1;
        if (rc < 0) snprintf(err, en, "cannot write %s", target_ini);
    }
    for (int i = 0; i < n; i++) free(rep[i]);
    free(rep); free(ls); free(ll); free(txt);
    return rc;
}

void migrate_report(const MigPlan* p, FILE* f) {
    fprintf(f, "%s in %s (web folder %s)\n", migrate_kind_name(p->kind), p->root, p->docroot);
    int add = 0;
    for (int i = 0; i < p->n; i++) add += !p->sites[i].skip;
    fprintf(f, "sites: %d to add, %d skipped\n", add, p->n - add);
    for (int i = 0; i < p->n; i++) {
        const MigSite* s = &p->sites[i];
        fprintf(f, "  %c %-24s %s%s%s%s%s\n", s->skip ? '-' : '+', s->name[0] ? s->name : "(none)", s->folder,
                s->host[0] ? "  [" : "", s->host, s->host[0] ? "]" : "", "");
        if (s->skip) fprintf(f, "      skipped: %s\n", s->why);
    }
    fprintf(f, "php.ini: %s\n", p->php_ini[0] ? p->php_ini : "(not found)");
    for (int i = 0; i < p->nsettings; i++) fprintf(f, "  %s = %s\n", p->settings[i].key, p->settings[i].value);
    if (p->nextensions) {
        fputs("  extensions:", f);
        for (int i = 0; i < p->nextensions; i++) fprintf(f, " %s", p->extensions[i]);
        fputc('\n', f);
    }
    fputs("databases: export them with mysqldump and import the .sql (or .sql.gz) file in SegVault\n", f);
}

void migrate_free(MigPlan* p) { free(p->sites); p->sites = NULL; p->n = 0; }
