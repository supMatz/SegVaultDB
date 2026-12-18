// Import di uno script / dump SQL da file in streaming (P4.6): vedi sql_import.h.
// Prima un dump da 300 MB passava tutto in memoria due volte (file + traduzione) e oltre i 256 MB la GUI si
// rifiutava con un errore senza senso. Qui: letture da 1 MB, statement eseguiti appena completi, transazioni a
// blocchi quando il file non ne gestisce (con synchronous = FULL un dump di INSERT da una riga faceva un fsync per
// riga), errore con numero dello statement e posizione nel file.
#include "sql_import.h"
#include "mysql_import.h"
#include "gunzip.h"
#include "../bridge/db_api.h"
#include "../../include/sv_strbuf.h"
#include "../platform_compat.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#define CHUNK (1u << 20)
#define BATCH_BYTES (16u << 20)        // al massimo ~16 MB di testo per transazione (memoria del motore limitata)

typedef struct {
    const SqlImportOptions* opt;
    SqlImportProgress* p;
    SvStrBuf  q;                        // testo dello statement con il '\0'
    bool      own_tx;                   // il file usa BEGIN / COMMIT: niente transazioni a blocchi
    bool      in_batch;
    int       nbatch;
    size_t    batch_bytes;
    long long pos;                      // byte di testo letti fino al blocco corrente (per gli errori)
    long long index;                    // numero dello statement corrente nel file (da 1)
    long long tx_start;                 // statement del BEGIN della transazione del file aperta (0 = nessuna)
    bool      failed;
} Imp;

// (timespec_get / TIME_UTC mancano nella MinGW di Ubuntu della CI: la build Windows della 1.8.0 non compilava)
static double now_s(void) { return sv_get_time_ms() / 1000.0; }

static bool word_is(const char* s, size_t n, const char* w) {
    size_t l = strlen(w);
    return n >= l && !strncasecmp(s, w, l) && (n == l || !(isalnum((unsigned char)s[l]) || s[l] == '_'));
}

static bool strcasestr_n(const char* s, size_t n, const char* w) {   // ROLLBACK TO SAVEPOINT non chiude
    size_t l = strlen(w);
    for (size_t i = 0; i + l <= n && i < 64; i++)
        if (!strncasecmp(s + i, w, l)) return true;
    return false;
}

static bool run(Imp* m, const char* sql) {
    QueryResult* r = db_execute(sql);
    bool ok = r && r->success;
    if (r && ok) m->p->rows += r->rows_affected;
    if (!ok && (!m->p->error[0] || m->opt->on_error)) {
        size_t l = strlen(sql), w = m->opt->on_error ? 80 : 120;   // la CLI ne stampa fino a 100: righe più corte
        char head[160], msg[sizeof(m->p->error)];
        snprintf(head, sizeof(head), "%.*s%s", (int)(l < w ? l : w), sql, l > w ? "..." : "");
        for (char* c = head; *c; c++) if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
        snprintf(msg, sizeof(msg), "statement %lld (near byte %lld): %.400s -- %s", m->index, m->pos,
                 r ? r->error : "out of memory", head);
        if (!m->p->error[0]) { memcpy(m->p->error, msg, sizeof(msg)); m->p->failed_at = m->index; }
        if (m->opt->on_error) m->opt->on_error(m->opt->error_ud, msg);
    }
    db_result_free(r);
    return ok;
}

static void batch_end(Imp* m) {
    if (!m->in_batch) return;
    m->in_batch = false;
    m->nbatch = 0;
    m->batch_bytes = 0;
    run(m, "COMMIT");
}

static bool on_stmt(void* ud, const char* s, size_t n) {
    Imp* m = ud;
    if (m->opt->cancel && atomic_load(m->opt->cancel)) { m->p->cancelled = true; return false; }
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    if (!n) return true;
    m->index++;
    if (m->index < m->opt->start_statement) {
        // ripresa: gli statement già importati si saltano, ma USE e SET danno il contesto a quelli dopo
        m->p->resumed++;
        if (!(word_is(s, n, "USE") || word_is(s, n, "SET"))) return true;
        batch_end(m);
        m->q.n = 0;
        svsb_put(&m->q, s, n);
        if (m->q.oom) { snprintf(m->p->error, sizeof(m->p->error), "out of memory"); m->failed = true; return false; }
        if (!run(m, m->q.p)) { m->p->errors++; if (!m->opt->force) { m->failed = true; return false; } }
        return true;
    }
    bool txs = word_is(s, n, "BEGIN") || word_is(s, n, "START") || word_is(s, n, "COMMIT") || word_is(s, n, "ROLLBACK") ||
               word_is(s, n, "SAVEPOINT") || word_is(s, n, "RELEASE");
    bool dml = word_is(s, n, "INSERT") || word_is(s, n, "UPDATE") || word_is(s, n, "DELETE") || word_is(s, n, "REPLACE");
    if (txs && !m->own_tx) { batch_end(m); m->own_tx = true; }   // il file gestisce le sue transazioni
    if (word_is(s, n, "BEGIN") || word_is(s, n, "START")) m->tx_start = m->index;
    else if (word_is(s, n, "COMMIT") || (word_is(s, n, "ROLLBACK") && !strcasestr_n(s, n, " TO "))) m->tx_start = 0;
    if (!dml) batch_end(m);                                        // DDL, SET, ...: fuori dai blocchi
    else if (!m->own_tx && !m->in_batch) { if (run(m, "BEGIN")) m->in_batch = true; }
    m->q.n = 0;
    svsb_put(&m->q, s, n);
    if (m->q.oom) { snprintf(m->p->error, sizeof(m->p->error), "out of memory"); m->failed = true; return false; }
    bool ok = run(m, m->q.p);
    m->p->statements++;
    if (!ok) {
        m->p->errors++;
        if (!m->opt->force) { m->failed = true; return false; }
    }
    if (m->in_batch) {
        m->nbatch++;
        m->batch_bytes += n;
        int lim = m->opt->batch > 0 ? m->opt->batch : 1000;
        if (m->nbatch >= lim || m->batch_bytes >= BATCH_BYTES) batch_end(m);
    }
    return true;
}

static void report(Imp* m, double t0) {
    m->p->seconds = now_s() - t0;
    if (m->opt->progress) m->opt->progress(m->opt->ud, m->p);
}

static size_t file_read(void* ud, void* buf, size_t n) { return fread(buf, 1, n, (FILE*)ud); }

// prossimo blocco di testo: dal file o decompresso; 0 alla fine, -1 se il .gz è rovinato
static long next_chunk(FILE* f, SvGunzip* z, char* buf, size_t cap) {
    if (!z) return (long)fread(buf, 1, cap, f);
    size_t got = 0;
    while (got < cap) {                                      // blocchi pieni: meno giri nello splitter
        long r = sv_gunzip_read(z, buf + got, cap - got);
        if (r < 0) return -1;
        if (!r) break;
        got += (size_t)r;
    }
    return (long)got;
}

bool sql_import_file(const char* path, const SqlImportOptions* opt, SqlImportProgress* p) {
    SqlImportOptions none;
    memset(&none, 0, sizeof(none));
    if (!opt) opt = &none;
    memset(p, 0, sizeof(*p));
    double t0 = now_s();
    FILE* f = fopen(path, "rb");
    if (!f) { snprintf(p->error, sizeof(p->error), "cannot open %s", path); return false; }
#ifdef _WIN32
    struct _stat64 sb;                                       // (oltre i 2 GB anche con MinGW)
    if (_stat64(path, &sb) == 0) p->bytes_total = (long long)sb.st_size;
#else
    struct stat sb;
    if (stat(path, &sb) == 0) p->bytes_total = (long long)sb.st_size;
#endif
    char* buf = malloc(CHUNK + 1);
    if (!buf) { fclose(f); snprintf(p->error, sizeof(p->error), "out of memory"); return false; }
    Imp m;
    memset(&m, 0, sizeof(m));
    m.opt = opt;
    m.p = p;
    if (opt->database && opt->database[0]) {
        // il database di destinazione si crea se manca (mysql -D lo vorrebbe già esistente: qui si importa e basta)
        SvStrBuf u = {0}, name = {0};
        svsb_puts(&name, "`");
        for (const char* c = opt->database; *c; c++) { if (*c == '`') svsb_puts(&name, "`"); svsb_put(&name, c, 1); }
        svsb_puts(&name, "`");
        svsb_puts(&u, "CREATE DATABASE IF NOT EXISTS ");
        if (name.p) svsb_puts(&u, name.p);
        bool ok = !u.oom && !name.oom && run(&m, u.p);
        u.n = 0;
        svsb_puts(&u, "USE ");
        if (name.p) svsb_puts(&u, name.p);
        ok = ok && !u.oom && run(&m, u.p);
        free(u.p);
        free(name.p);
        if (!ok) { free(buf); fclose(f); return false; }
    }
    uint8_t magic[3];
    size_t nm = fread(magic, 1, sizeof(magic), f);
    SvGunzip* z = NULL;
    if (sv_is_gzip(magic, nm)) {
        p->gzip = true;
        z = sv_gunzip_new(file_read, f);
        if (!z) { free(buf); fclose(f); snprintf(p->error, sizeof(p->error), "out of memory"); return false; }
    }
    rewind(f);
    long got = next_chunk(f, z, buf, CHUNK);
    if (got < 0) got = 0;                                    // (l'errore si riporta sotto)
    buf[got] = '\0';
    p->mysql_dump = mysql_looks_like_dump(buf);              // (sui primi MB: intestazione, ENGINE=, DELIMITER)
    SqlStream* x = sqls_new(p->mysql_dump, on_stmt, &m);
    bool ok = x != NULL;
    while (ok && got > 0) {
        p->text_bytes += (long long)got;
        p->bytes_done = z ? sv_gunzip_in_bytes(z) : p->text_bytes;
        if (!sqls_feed(x, buf, (size_t)got)) { snprintf(p->error, sizeof(p->error), "out of memory"); ok = false; break; }
        m.pos = p->text_bytes;
        if (m.failed || p->cancelled) break;
        report(&m, t0);
        got = next_chunk(f, z, buf, CHUNK);
    }
    if (ok && ferror(f)) { snprintf(p->error, sizeof(p->error), "cannot read %s", path); ok = false; }
    else if (ok && got < 0) {
        // si ferma prima dello statement a metà: quelli completi sono già stati eseguiti
        snprintf(p->error, sizeof(p->error), "%s: %s (after %lld bytes of SQL)", path, sv_gunzip_error(z), p->text_bytes);
        ok = false;
    }
    if (ok && !m.failed && !p->cancelled && !sqls_finish(x)) { snprintf(p->error, sizeof(p->error), "out of memory"); ok = false; }
    if (x) p->skipped = sqls_stats(x)->skipped;
    batch_end(&m);                                           // le righe importate fino all'errore restano (come mysql)
    if (m.failed && m.tx_start) {
        // la transazione del file era a metà: si annulla tutta (come mysql che chiude la connessione)
        // e si riprende dal suo BEGIN, altrimenti le righe prima dell'errore andrebbero perse
        db_result_free(db_execute("ROLLBACK"));
        p->resume_at = m.tx_start;
    } else if (m.failed) p->resume_at = p->failed_at;
    sqls_free(x);
    sv_gunzip_free(z);
    free(m.q.p);
    free(buf);
    fclose(f);
    report(&m, t0);
    return ok && !m.failed && !p->cancelled;
}
