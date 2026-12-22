/*
SCOPO: assistente SQL con l'API Messages di Claude (AP4), vedi assistant.h.
*/
#include "assistant.h"
#include "sites.h"
#include "../server/json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

#define ASSIST_MODEL "claude-opus-5-5"
#define ASSIST_SCHEMA_MAX (200u << 10)       // oltre, lo schema si tronca: la richiesta resta piccola

char* assistant_request_json(int provider, const char* model, const char* db, const char* schema, const char* stmt, const char* question) {
    bool oai = provider == ASSIST_OPENAI;
    JsonBuf b = {0};
    jb_lit(&b, "{\"model\":");
    jb_str(&b, model && model[0] ? model : oai ? "" : ASSIST_MODEL);
    // compatibile OpenAI: il sistema è il primo messaggio; max_tokens resta al server (i modelli che ragionano ne usano molti)
    if (oai) jb_lit(&b, ",\"stream\":false,\"messages\":[{\"role\":\"system\",\"content\":");   // jb_lit vuole un letterale
    else jb_lit(&b, ",\"max_tokens\":16000,\"fallbacks\":\"default\",\"system\":");
    JsonBuf s = {0};
    jb_printf(&s, "You write SQL for SegVaultDB, a MySQL-compatible database. The current database is `%.64s`.\n"
                  "Answer with the SQL in one ```sql block (MySQL syntax, only tables and columns of the schema below). "
                  "Before the block, explain it in a few short plain sentences in the language of the question; "
                  "when the question is about speed, say which indexes would help and include the CREATE INDEX statements. "
                  "Never invent tables or columns: if the schema cannot answer, say so and write no SQL.\n\n"
                  "Schema (SHOW CREATE TABLE):\n", db && db[0] ? db : "(none)");
    size_t sl = schema ? strlen(schema) : 0;
    if (sl > ASSIST_SCHEMA_MAX) sl = ASSIST_SCHEMA_MAX;
    if (sl) jb_raw(&s, schema, sl); else jb_lit(&s, "(no tables)\n");
    if (schema && strlen(schema) > sl) jb_lit(&s, "\n(schema truncated)\n");
    jb_raw(&s, "", 1);
    jb_str(&b, s.oom ? "" : s.data);
    if (oai) jb_lit(&b, "},{\"role\":\"user\",\"content\":");
    else jb_lit(&b, ",\"messages\":[{\"role\":\"user\",\"content\":");
    JsonBuf u = {0};
    if (stmt && stmt[0]) jb_printf(&u, "Statement in the editor:\n```sql\n%s\n```\n\n", stmt);
    jb_printf(&u, "%s", question ? question : "");
    jb_raw(&u, "", 1);
    jb_str(&b, u.oom ? "" : u.data);
    jb_lit(&b, "}]}");
    jb_raw(&b, "", 1);
    bool oom = b.oom || s.oom || u.oom;
    free(s.data);
    free(u.data);
    if (oom) { free(b.data); return NULL; }
    return b.data;
}


char* assistant_chat_json(int provider, const char* model, const char* context, const char* const* turns, int nturns) {
    bool oai = provider == ASSIST_OPENAI;
    JsonBuf b = {0};
    jb_lit(&b, "{\"model\":");
    jb_str(&b, model && model[0] ? model : oai ? "" : ASSIST_MODEL);
    if (oai) jb_lit(&b, ",\"stream\":false,\"messages\":[{\"role\":\"system\",\"content\":");
    else jb_lit(&b, ",\"max_tokens\":16000,\"fallbacks\":\"default\",\"system\":");
    JsonBuf s = {0};
    jb_lit(&s, "You are the assistant inside SegVaultDB, a MySQL-compatible database with a SQL editor, an ER/UML designer, "
               "a Learn page with SQL exercises and a local web server. Answer in the language of the question, briefly. "
               "Put any SQL in ```sql blocks (MySQL syntax, only tables and columns that exist). "
               "For an exercise, give hints before the full solution.\n\nWhat the user sees now:\n");
    size_t cl = context ? strlen(context) : 0;
    if (cl > ASSIST_CONTEXT_MAX) cl = ASSIST_CONTEXT_MAX;
    if (cl) jb_raw(&s, context, cl); else jb_lit(&s, "(nothing)\n");
    if (context && strlen(context) > cl) jb_lit(&s, "\n(context truncated)\n");
    jb_raw(&s, "", 1);
    jb_str(&b, s.oom ? "" : s.data);
    if (oai) jb_lit(&b, "}");
    else jb_lit(&b, ",\"messages\":[");
    for (int i = 0; i < nturns; i++) {
        if (oai || i) jb_lit(&b, ",");
        if (i % 2) jb_lit(&b, "{\"role\":\"assistant\",\"content\":");
        else jb_lit(&b, "{\"role\":\"user\",\"content\":");
        jb_str(&b, turns[i] ? turns[i] : "");
        jb_lit(&b, "}");
    }
    jb_lit(&b, "]}");
    jb_raw(&b, "", 1);
    bool oom = b.oom || s.oom;
    free(s.data);
    if (oom) { free(b.data); return NULL; }
    return b.data;
}

// una riga di testo: dentro un blocco ```sql com'è, fuori come commento (vuote restano vuote)
static void put_line(JsonBuf* o, const char* p, size_t n, bool code) {
    while (n && (p[n - 1] == '\r' || p[n - 1] == ' ')) n--;
    if (!code && n) jb_lit(o, "-- ");
    jb_raw(o, p, n);
    jb_lit(o, "\n");
}

// testo di una risposta per l'editor; il ragionamento <think>…</think> dei modelli locali (Qwen, DeepSeek) si salta
static void add_text(JsonBuf* o, const char* s, size_t len, bool raw) {
    const char* end = s + len;
    const char* th = len >= 7 ? strstr(s, "<think>") : NULL;
    const char* te = th ? strstr(th, "</think>") : NULL;
    if (te && te < end) s = te + 8;                      // shortcut: solo il primo blocco, gli altri restano nel testo
    if (raw) {                                           // chat: il testo com'è, senza righe vuote in testa
        while (s < end && (*s == '\n' || *s == '\r' || *s == ' ')) s++;
        if (o->len && s < end) jb_lit(o, "\n");
        jb_raw(o, s, (size_t)(end - s));
        return;
    }
    bool code = false;
    for (const char* p = s; p < end; ) {
        const char* nl = memchr(p, '\n', (size_t)(end - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
        const char* q = p;
        while (q < p + n && (*q == ' ' || *q == '\t')) q++;
        if (p + n - q >= 3 && !strncmp(q, "```", 3)) code = !code;   // ```sql apre, ``` chiude
        else if (o->len || n) put_line(o, p, n, code);   // niente righe vuote in testa
        p += n + (nl ? 1 : 0);
    }
}

static char* parse_reply(const char* json, size_t len, bool raw, char* err, size_t errn) {
    char perr[120];
    JsonVal* v = json_parse(json, len, perr, sizeof(perr));
    if (!v || v->type != JSON_OBJECT) {
        snprintf(err, errn, "The assistant sent an answer that is not JSON");
        json_free(v);
        return NULL;
    }
    const JsonVal* e = json_get(v, "error");             // {"error":{"message":...}}; Ollama: {"error":"..."}
    if (e && (e->type == JSON_OBJECT || e->type == JSON_STRING)) {
        const JsonVal* m = e->type == JSON_STRING ? e : json_get(e, "message");
        snprintf(err, errn, "The assistant answered with an error: %.300s", m && m->type == JSON_STRING ? m->str : "error");
        json_free(v);
        return NULL;
    }
    const JsonVal* sr = json_get(v, "stop_reason");
    if (sr && sr->type == JSON_STRING && !strcmp(sr->str, "refusal")) {
        snprintf(err, errn, "The assistant declined to answer this request");
        json_free(v);
        return NULL;
    }
    JsonBuf o = {0};
    const JsonVal* ch = json_get(v, "choices");          // compatibile OpenAI: choices[0].message.content
    if (ch && ch->type == JSON_ARRAY && ch->count > 0) {
        const JsonVal* fr = json_get(&ch->items[0], "finish_reason");
        const JsonVal* msg = json_get(&ch->items[0], "message");
        const JsonVal* x = msg ? json_get(msg, "content") : NULL;
        if (fr && fr->type == JSON_STRING && !strcmp(fr->str, "content_filter")) {
            snprintf(err, errn, "The assistant declined to answer this request");
            json_free(v);
            return NULL;
        }
        if (x && x->type == JSON_STRING) add_text(&o, x->str, x->len, raw);
    }
    const JsonVal* c = json_get(v, "content");
    for (int i = 0; c && c->type == JSON_ARRAY && i < c->count; i++) {
        const JsonVal* t = json_get(&c->items[i], "type");
        const JsonVal* x = json_get(&c->items[i], "text");
        if (!t || t->type != JSON_STRING || strcmp(t->str, "text") || !x || x->type != JSON_STRING) continue;   // thinking e altri blocchi
        add_text(&o, x->str, x->len, raw);
    }
    json_free(v);
    while (o.len && o.data[o.len - 1] == '\n') o.len--;
    if (o.oom || !o.len) {
        free(o.data);
        snprintf(err, errn, o.oom ? "Out of memory" : "The assistant sent no text");
        return NULL;
    }
    jb_raw(&o, "", 1);
    if (o.oom) { free(o.data); snprintf(err, errn, "Out of memory"); return NULL; }
    return o.data;
}

char* assistant_parse_reply(const char* json, size_t len, char* err, size_t errn) { return parse_reply(json, len, false, err, errn); }

// file temporaneo nuovo, leggibile solo dall'utente (vi finisce la chiave); false se non si crea
static bool private_temp(char* out, size_t n) {
#ifdef _WIN32
    char dir[MAX_PATH] = "";
    DWORD l = GetTempPathA(sizeof(dir), dir);           // la cartella temporanea dell'utente
    if (l == 0 || l >= sizeof(dir) || n < MAX_PATH) return false;
    return GetTempFileNameA(dir, "sva", 0, out) != 0;
#else
    const char* d = getenv("TMPDIR");
    if ((size_t)snprintf(out, n, "%s/segvault-assist-XXXXXX", d && d[0] == '/' ? d : "/tmp") >= n) return false;
    int fd = mkstemp(out);                               // 0600, nome non prevedibile
    if (fd < 0) return false;
    close(fd);
    return true;
#endif
}

static bool write_all(const char* path, const char* s) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(s, 1, strlen(s), f) == strlen(s);
    return fclose(f) == 0 && ok;
}

static char* read_all(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* buf = n >= 0 && n < (16L << 20) ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) { buf[n] = '\0'; *len = (size_t)n; }
    return buf;
}

// riga "header = ..." per curl -K: le virgolette e le barre del valore vanno precedute da "\"
static void cfg_header(JsonBuf* b, const char* name, const char* value) {
    jb_printf(b, "header = \"%s: ", name);
    for (const char* p = value; *p; p++) {
        if (*p == '\n' || *p == '\r') continue;
        if (*p == '"' || *p == '\\') jb_lit(b, "\\");
        jb_raw(b, p, 1);
    }
    jb_lit(b, "\"\n");
}

// token del login `ant auth login` (ant auth print-credentials --access-token); false se ant non c'è o non è collegato
static bool ant_token(char* tok, size_t n) {
    char log[1100];
    if (!private_temp(log, sizeof(log))) return false;
    const char* argv[] = { "ant", "auth", "print-credentials", "--access-token", NULL };
    bool ok = sites_run_wait(argv, NULL, log, 30) == 0;
    size_t len = 0;
    char* s = ok ? read_all(log, &len) : NULL;
    remove(log);
    while (s && len && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ')) s[--len] = '\0';
    ok = s && len && len < n && !strchr(s, '\n');
    if (ok) memcpy(tok, s, len + 1);
    if (s) { memset(s, 0, len); free(s); }
    return ok;
}

static const char* pick(const char* a, const char* b) { return a && a[0] ? a : b; }

// modello sconosciuto al server compatibile OpenAI: GET …/models e i nomi in coda all'errore
static void add_models(const char* fcfg, const char* fout, const char* base, char* err, size_t errn) {
    char url[1100];
    size_t bl = strlen(base);
    snprintf(url, sizeof(url), "%.*s/models", (int)(bl && base[bl - 1] == '/' ? bl - 1 : bl), base);
    const char* argv[] = { "curl", "-sS", "--max-time", "10", "-K", fcfg, "-o", fout, url, NULL };
    size_t len = 0, el = strlen(err);
    char* r = sites_run_wait(argv, NULL, NULL, 15) == 0 ? read_all(fout, &len) : NULL;
    char perr[120];
    JsonVal* v = r ? json_parse(r, len, perr, sizeof(perr)) : NULL;
    const JsonVal* d = v && v->type == JSON_OBJECT ? json_get(v, "data") : NULL;
    for (int i = 0; d && d->type == JSON_ARRAY && i < d->count && el + 1 < errn; i++) {
        const JsonVal* id = json_get(&d->items[i], "id");
        if (id && id->type == JSON_STRING) el += (size_t)snprintf(err + el, errn - el, "%s%.200s", i ? ", " : el && err[el - 1] == '.' ? " Models on this server: " : ". Models on this server: ", id->str);
    }
    json_free(v);
    free(r);
}

typedef struct { const char *db, *schema, *stmt, *question, *context; const char* const* turns; int nturns; } Req;

static char* request(const AssistConfig* c, const Req* r, char* err, size_t errn) {
    bool chat = r->turns != NULL;
    bool oai = c && c->provider == ASSIST_OPENAI;
    // AS1: con una configurazione dalle impostazioni niente ripiego sulle variabili d'ambiente
    const char* key = c ? pick(c->key, NULL) : pick(getenv("ANTHROPIC_API_KEY"), NULL);
    const char* model = c ? pick(c->model, NULL) : pick(getenv("SEGVAULT_ASSIST_MODEL"), NULL);
    const char* base = pick(c ? c->url : NULL, oai ? "http://localhost:11434/v1" : pick(getenv("ANTHROPIC_BASE_URL"), "https://api.anthropic.com"));
    char b1[1100];
    const char* host = strstr(base, "://");
    const char* sl = host ? strchr(host + 3, '/') : NULL;
    if (oai && host && (!sl || !sl[1])) {                // solo host:porta: i server compatibili OpenAI stanno su /v1
        snprintf(b1, sizeof(b1), "%.*s/v1", sl ? (int)(sl - base) : (int)strlen(base), base);
        base = b1;
    }
    char tok[4096] = "";
    if (c && !model) {
        snprintf(err, errn, "No model set: write the model name in Settings > Assistant");
        return NULL;
    }
    if (!oai && !key && !ant_token(tok, sizeof(tok))) {
        snprintf(err, errn, "No Claude login: run `ant auth login` or set an API key in Settings > Assistant");
        return NULL;
    }
    int pv = oai ? ASSIST_OPENAI : ASSIST_CLAUDE;
    char* body = chat ? assistant_chat_json(pv, model, r->context, r->turns, r->nturns)
                      : assistant_request_json(pv, model, r->db, r->schema, r->stmt, r->question);
    if (!body) { snprintf(err, errn, "Out of memory"); return NULL; }
    JsonBuf cfg = {0};
    if (oai) {
        if (key) {                                       // Ollama e LM Studio non vogliono chiave
            char bearer[1100];
            snprintf(bearer, sizeof(bearer), "Bearer %s", key);
            cfg_header(&cfg, "Authorization", bearer);
            memset(bearer, 0, sizeof(bearer));
        }
    } else if (tok[0]) {
        char bearer[4200];
        snprintf(bearer, sizeof(bearer), "Bearer %s", tok);
        cfg_header(&cfg, "Authorization", bearer);
        memset(bearer, 0, sizeof(bearer));
    } else cfg_header(&cfg, "x-api-key", key);
    memset(tok, 0, sizeof(tok));
    if (!oai) {
        cfg_header(&cfg, "anthropic-version", "2026-10-21");
        cfg_header(&cfg, "anthropic-beta", "server-side-fallback-2026-07-01");
    }
    cfg_header(&cfg, "content-type", "application/json");
    jb_raw(&cfg, "", 1);

    char fcfg[1100], fbody[1100], fout[1100];
    bool made = !cfg.oom && private_temp(fcfg, sizeof(fcfg));
    bool made_b = made && private_temp(fbody, sizeof(fbody));
    bool made_o = made_b && private_temp(fout, sizeof(fout));
    bool ok = made_o && write_all(fcfg, cfg.data) && write_all(fbody, body);
    if (cfg.data) { memset(cfg.data, 0, cfg.len); free(cfg.data); }
    free(body);
    char* text = NULL;
    if (ok) {
        const char* path = oai ? "/chat/completions" : "/v1/messages";
        char url[1200], data[1200];
        snprintf(url, sizeof(url), "%s%s", base, path);
        size_t ul = strlen(url) - strlen(path);
        if (ul && url[ul - 1] == '/') memmove(url + ul - 1, url + ul, strlen(url + ul) + 1);   // "…/" + "/v1"
        snprintf(data, sizeof(data), "@%s", fbody);
        const char* argv[] = { "curl", "-sS", "--max-time", "300", "-K", fcfg, "--data-binary", data, "-o", fout, url, NULL };
        int rc = sites_run_wait(argv, NULL, NULL, 310);
        size_t len = 0;
        char* reply = rc == 0 ? read_all(fout, &len) : NULL;
        if (rc != 0) snprintf(err, errn, rc == -1 ? "curl is missing, was stopped or did not finish in 5 minutes"
                                                  : "The assistant at %.900s could not be reached", base);
        else if (!reply) snprintf(err, errn, "The assistant's answer could not be read");
        else text = parse_reply(reply, len, chat, err, errn);
        if (!text && oai && reply && strstr(err, "model") && (strstr(err, "not exist") || strstr(err, "not found")))
            add_models(fcfg, fout, base, err, errn);
        free(reply);
    } else snprintf(err, errn, "Cannot write a temporary file for the request");
    if (made) { write_all(fcfg, ""); remove(fcfg); }     // svuotato prima: la chiave non resta sul disco
    if (made_b) remove(fbody);
    if (made_o) remove(fout);
    return text;
}

char* assistant_ask(const AssistConfig* c, const char* db, const char* schema, const char* stmt, const char* question, char* err, size_t errn) {
    return request(c, &(Req){ .db = db, .schema = schema, .stmt = stmt, .question = question }, err, errn);
}

char* assistant_chat(const AssistConfig* c, const char* context, const char* const* turns, int nturns, char* err, size_t errn) {
    if (!turns || nturns < 1 || nturns % 2 == 0) { snprintf(err, errn, "Write a question first"); return NULL; }
    return request(c, &(Req){ .context = context, .turns = turns, .nturns = nturns }, err, errn);
}

char* assistant_sql_block(const char* reply) {
    for (const char* f = reply ? strstr(reply, "```") : NULL; f; f = strstr(f + 3, "```")) {
        const char* lang = f + 3;
        const char* nl = strchr(lang, '\n');
        if (!nl) return NULL;
        size_t ln = (size_t)(nl - lang);
        while (ln && (lang[ln - 1] == ' ' || lang[ln - 1] == '\r')) ln--;
        const char* end = strstr(nl + 1, "```");
        if (!end) return NULL;
        if (ln == 0 || (ln == 3 && !strncasecmp(lang, "sql", 3)) || (ln == 5 && !strncasecmp(lang, "mysql", 5))) {
            size_t n = (size_t)(end - nl - 1);
            char* o = malloc(n + 1);
            if (o) { memcpy(o, nl + 1, n); o[n] = 0; }
            return o;
        }
        f = end;    // blocco in un'altra lingua: si salta tutto
    }
    return NULL;
}
