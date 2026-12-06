/*
SCOPO: segvault.json del progetto (P4.24, P4.10): versione di PHP, estensioni e impostazioni -d del suo pool, processi
       da avviare con il sito ("procs", con --allow-procs). Diviso da server.c (CR-M6); i tipi comuni stanno in
       server_int.h.
*/
#include "server_int.h"

// P4.24: segvault.json del progetto (nella cartella del sito o, se è public/, in quella sopra): versione di PHP e
// impostazioni -d in più ("extension=redis\nmemory_limit=1G", ordinate: la chiave del pool). false se non c'è
//   { "php": "8.3", "extensions": ["redis", "intl"], "ini": { "memory_limit": "1G", "display_errors": false } }
// Nomi di estensioni e chiavi solo [A-Za-z0-9_.], valori senza a capo (vanno a php-cgi come argomenti, senza shell):
// il resto si salta. Niente di più di quello che il codice del sito può già fare
static bool ini_name_ok(const char* s, size_t n) {
    if (!n || n > 64) return false;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '.') return false;
    return true;
}
static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
// segvault.json del progetto di root (nella cartella o sopra public/): l'oggetto JSON (json_free) e dove sta; NULL se
// non c'è o non è JSON valido (detto nel log)
static JsonVal* manifest_load(const char* root, char* where, size_t wn) {
    where[0] = '\0';
    if (!root) return NULL;
    char p[4200];
    FILE* f = NULL;
    size_t rl = strlen(root);
    snprintf(p, sizeof(p), "%.4000s/segvault.json", root);
    if (!(f = fopen(p, "rb" SV_FE)) && rl > 7 && !strcmp(root + rl - 7, "/public")) {
        snprintf(p, sizeof(p), "%.*s/segvault.json", (int)(rl - 7), root);
        f = fopen(p, "rb" SV_FE);
    }
    if (!f) return NULL;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    buf[n] = '\0';
    if (more) { fprintf(stderr, "[segvault.json] %s is larger than 16 KB: ignored\n", p); return NULL; }   // (P3.11: era letto a metà)
    char err[200];
    JsonVal* j = json_parse(buf, n, err, sizeof(err));
    if (!j || j->type != JSON_OBJECT) { json_free(j); fprintf(stderr, "[segvault.json] %s is not valid JSON: ignored (%s)\n", p, j ? "not an object" : err); return NULL; }
    snprintf(where, wn, "%s", p);
    return j;
}
bool php_manifest(const char* root, char* ver, size_t vn, char* extra, size_t en, char* where, size_t wn) {
    ver[0] = extra[0] = '\0';
    JsonVal* j = manifest_load(root, where, wn);
    if (!j) return false;
    const JsonVal* v = json_get(j, "php");
    if (v && v->type == JSON_STRING && fcgi_version_match(v->str, v->str)) snprintf(ver, vn, "%.20s", v->str);
    else if (v && v->type == JSON_NUMBER && v->num_text) snprintf(ver, vn, "%.20s", v->num_text);   // "php": 8.3
    // righe senza tetto (P3.11: oltre 40 estensioni / 80 righe e i valori da 500 byte in su sparivano senza avviso);
    // il file è al massimo 16 KB
    const JsonVal* ex = json_get(j, "extensions");
    const JsonVal* ini = json_get(j, "ini");
    int cap = (ex && ex->type == JSON_ARRAY ? ex->count : 0) + (ini && ini->type == JSON_OBJECT ? ini->count : 0);
    char** lines = malloc(sizeof(char*) * (size_t)(cap ? cap : 1));
    int nl = 0;
    if (!lines) { json_free(j); return false; }
    for (int i = 0; ex && ex->type == JSON_ARRAY && i < ex->count; i++) {
        const JsonVal* e = &ex->items[i];
        if (e->type != JSON_STRING || !ini_name_ok(e->str, e->len)) continue;
        bool zend = !strcmp(e->str, "opcache") || !strcmp(e->str, "xdebug");   // estensioni Zend
        size_t l = e->len + 20;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", zend ? "zend_extension" : "extension", e->str); nl++; }
    }
    for (int i = 0; ini && ini->type == JSON_OBJECT && i < ini->count; i++) {
        const char* k = ini->keys[i];
        const JsonVal* x = &ini->items[i];
        const char* val;
        if (x->type == JSON_STRING && !memchr(x->str, '\n', x->len) && !memchr(x->str, '\r', x->len) && strlen(x->str) == x->len)
            val = x->str;
        else if (x->type == JSON_NUMBER && x->num_text) val = x->num_text;
        else if (x->type == JSON_BOOL) val = x->boolean ? "On" : "Off";
        else continue;
        if (!ini_name_ok(k, strlen(k))) continue;
        size_t l = strlen(k) + strlen(val) + 2;
        if ((lines[nl] = malloc(l))) { snprintf(lines[nl], l, "%s=%s", k, val); nl++; }
    }
    json_free(j);
    qsort(lines, (size_t)nl, sizeof(char*), cmp_str);
    size_t at = 0;
    bool cut = false;
    for (int i = 0; i < nl; i++) {
        size_t l = strlen(lines[i]);
        if (at + l + 2 < en) { memcpy(extra + at, lines[i], l); at += l; extra[at++] = '\n'; }
        else cut = true;
        free(lines[i]);
    }
    free(lines);
    if (at) at--;                                          // (senza l'ultimo a capo)
    extra[at] = '\0';
    if (cut) fprintf(stderr, "[segvault.json] %s: the PHP settings do not fit in %u bytes: some are ignored\n", where, (unsigned)en);
    return true;
}

// P4.10: i "procs" del segvault.json del progetto di root, alla prima richiesta al sito (con --allow-procs)
//   "procs": [ { "name": "vite", "command": "npm run dev", "port": 5173 }, "php artisan queue:work" ]
void proj_procs(SvServer* s, const char* root) {
    if (!root || !s->psup) return;
    mx_lock(&s->svc_mx);
    bool seen = false;
    for (int i = 0; i < s->n_proc_roots && !seen; i++) seen = !strcmp(s->proc_roots[i], root);
    if (!seen) {                                           // (P3.11: oltre 64 progetti i loro procs non partivano)
        char** nr = realloc(s->proc_roots, sizeof(char*) * (size_t)(s->n_proc_roots + 1));
        char* d = nr ? strdup(root) : NULL;
        if (nr) s->proc_roots = nr;
        if (d) s->proc_roots[s->n_proc_roots++] = d;
        else seen = true;                                  // senza memoria: non si avvia (e non si riprova a vuoto)
    }
    mx_unlock(&s->svc_mx);
    if (seen) return;
    char where[4200];
    JsonVal* j = manifest_load(root, where, sizeof(where));
    const JsonVal* ps = j ? json_get(j, "procs") : NULL;
    if (ps && ps->type == JSON_ARRAY && ps->count > 0 && !s->cfg.allow_procs)
        fprintf(stderr, "[procs] %s lists %d process(es): start the server with --allow-procs to run them\n", where, ps->count);
    if (ps && ps->type == JSON_ARRAY && s->cfg.allow_procs && ps->count > 16)   // (P3.11: prima in silenzio)
        fprintf(stderr, "[procs] %s lists %d processes: only the first 16 are started\n", where, ps->count);
    for (int i = 0; ps && ps->type == JSON_ARRAY && s->cfg.allow_procs && i < ps->count && i < 16; i++) {
        const JsonVal* e = &ps->items[i];
        const char* cmd = e->type == JSON_STRING ? e->str : NULL;
        const char* nm = NULL;
        int port = 0;
        if (e->type == JSON_OBJECT) {
            const JsonVal* c = json_get(e, "command"), *n = json_get(e, "name"), *pt = json_get(e, "port");
            cmd = c && c->type == JSON_STRING ? c->str : NULL;
            nm = n && n->type == JSON_STRING ? n->str : NULL;
            port = pt && pt->type == JSON_NUMBER && pt->number > 0 && pt->number < 65536 ? (int)pt->number : 0;
        }
        if (!cmd || !cmd[0] || strchr(cmd, '\n')) continue;
        char key[4400], cwd[4200];
        snprintf(cwd, sizeof(cwd), "%s", where);
        char* sl = strrchr(cwd, '/');
        if (sl) *sl = '\0';                               // la cartella di segvault.json
        snprintf(key, sizeof(key), "%.4100s#%d", where, i);
        procs_ensure(s->psup, key, nm ? nm : cmd, cmd, cwd, port);
    }
    json_free(j);
}
