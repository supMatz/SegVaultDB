/*
SCOPO: assistente SQL con l'API Messages di Claude (AP4), vedi assistant.h.
*/
#include "assistant.h"
#include "sites.h"
#include "../server/json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// una riga di testo: dentro un blocco ```sql com'è, fuori come commento (vuote restano vuote)
static void put_line(JsonBuf* o, const char* p, size_t n, bool code) {
    while (n && (p[n - 1] == '\r' || p[n - 1] == ' ')) n--;
    if (!code && n) jb_lit(o, "-- ");
    jb_raw(o, p, n);
    jb_lit(o, "\n");
}

// testo di una risposta per l'editor; il ragionamento <think>…</think> dei modelli locali (Qwen, DeepSeek) si salta
static void add_text(JsonBuf* o, const char* s, size_t len) {
    const char* end = s + len;
    const char* th = len >= 7 ? strstr(s, "<think>") : NULL;
    const char* te = th ? strstr(th, "</think>") : NULL;
    if (te && te < end) s = te + 8;                      // shortcut: solo il primo blocco, gli altri restano nel testo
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

char* assistant_parse_reply(const char* json, size_t len, char* err, size_t errn) {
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
        if (x && x->type == JSON_STRING) add_text(&o, x->str, x->len);
    }
    const JsonVal* c = json_get(v, "content");
    for (int i = 0; c && c->type == JSON_ARRAY && i < c->count; i++) {
        const JsonVal* t = json_get(&c->items[i], "type");
        const JsonVal* x = json_get(&c->items[i], "text");
        if (!t || t->type != JSON_STRING || strcmp(t->str, "text") || !x || x->type != JSON_STRING) continue;   // thinking e altri blocchi
        add_text(&o, x->str, x->len);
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

char* assistant_ask(const AssistConfig* c, const char* db, const char* schema, const char* stmt, const char* question, char* err, size_t errn) {
    bool oai = c && c->provider == ASSIST_OPENAI;
    // AS1: con una configurazione dalle impostazioni niente ripiego sulle variabili d'ambiente
    const char* key = c ? pick(c->key, NULL) : pick(getenv("ANTHROPIC_API_KEY"), NULL);
    const char* model = c ? pick(c->model, NULL) : pick(getenv("SEGVAULT_ASSIST_MODEL"), NULL);
    const char* base = pick(c ? c->url : NULL, oai ? "http://localhost:11434/v1" : pick(getenv("ANTHROPIC_BASE_URL"), "https://api.anthropic.com"));
    char tok[4096] = "";
    if (c && !model) {
        snprintf(err, errn, "No model set: write the model name in Settings > Assistant");
        return NULL;
    }
    if (!oai && !key && !ant_token(tok, sizeof(tok))) {
        snprintf(err, errn, "No Claude login: run `ant auth login` or set an API key in Settings > Assistant");
        return NULL;
    }
    char* body = assistant_request_json(oai ? ASSIST_OPENAI : ASSIST_CLAUDE, model, db, schema, stmt, question);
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
        char url[1100], data[1200];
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
        else text = assistant_parse_reply(reply, len, err, errn);
        free(reply);
    } else snprintf(err, errn, "Cannot write a temporary file for the request");
    if (made) { write_all(fcfg, ""); remove(fcfg); }     // svuotato prima: la chiave non resta sul disco
    if (made_b) remove(fbody);
    if (made_o) remove(fout);
    return text;
}
