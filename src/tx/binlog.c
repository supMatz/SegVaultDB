// ─────────────────────────────────────────────────────────────────
// FILE: src/tx/binlog.c
// SCOPO: (P4.4 fase 3) log binario nel formato di MySQL 8 (binlog v4, eventi a righe, CRC32).
//        Vedi binlog.h per il quadro. Qui: codifica degli eventi, file e indice, buffer delle
//        transazioni, lettura per SHOW BINLOG EVENTS e per COM_BINLOG_DUMP.
// ─────────────────────────────────────────────────────────────────
#ifdef _WIN32
#define _CRT_RAND_S                                      // rand_s() per il server_uuid (deve precedere stdlib.h)
#endif
#include "binlog.h"
#include "wal.h"
#include "../catalog/schema.h"
#include "../table/binesc.h"
#include "platform_compat.h"
#include "platform_lock.h"
#include "sv_alloc.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

// ── tipi di evento ──
enum {
    EV_QUERY = 2, EV_ROTATE = 4, EV_FDE = 15, EV_XID = 16, EV_TABLE_MAP = 19,
    EV_WRITE_ROWS = 30, EV_UPDATE_ROWS = 31, EV_DELETE_ROWS = 32, EV_HEARTBEAT = 27
};
#define HDR_LEN        19
#define ARTIFICIAL_F   0x20
#define STMT_END_F     1
#define MERGE_LIMIT    8192           // un evento ROWS cresce fino a ~8 KB, poi se ne apre un altro
#define SERVER_VERSION "8.0.35-SegVaultDB"

// ── CRC-32 IEEE (lo stesso di zlib, quello che MySQL mette in coda a ogni evento) ──
static uint32_t crc32_ieee(uint32_t c, const void* buf, size_t n) {
    static uint32_t tab[256];
    static atomic_int ready;
    if (!atomic_load_explicit(&ready, memory_order_acquire)) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t r = i;
            for (int k = 0; k < 8; k++) r = (r >> 1) ^ (0xEDB88320u & (0u - (r & 1u)));
            tab[i] = r;                   // più thread possono riempirla insieme: scrivono gli stessi valori
        }
        atomic_store_explicit(&ready, 1, memory_order_release);
    }
    const uint8_t* p = buf;
    c = ~c;
    while (n--) c = tab[(c ^ *p++) & 0xff] ^ (c >> 8);
    return ~c;
}

// ── buffer di byte che cresce ──
typedef struct { uint8_t* p; size_t n, cap; } Buf;

static void b_need(Buf* b, size_t add) {
    if (b->n + add <= b->cap) return;
    size_t c = b->cap ? b->cap : 256;
    while (c < b->n + add) c *= 2;
    b->p = sv_realloc(b->p, c);
    b->cap = c;
}
static void b_put(Buf* b, const void* d, size_t n) { b_need(b, n); if (n) memcpy(b->p + b->n, d, n); b->n += n; }
static void b_u8(Buf* b, unsigned v) { uint8_t c = (uint8_t)v; b_put(b, &c, 1); }
static void b_le(Buf* b, uint64_t v, int n) { b_need(b, (size_t)n); for (int i = 0; i < n; i++) b->p[b->n++] = (uint8_t)(v >> (8 * i)); }
static void b_be(Buf* b, uint64_t v, int n) { b_need(b, (size_t)n); for (int i = n - 1; i >= 0; i--) b->p[b->n++] = (uint8_t)(v >> (8 * i)); }
static void b_lenenc(Buf* b, uint64_t v) {
    if (v < 251) b_u8(b, (unsigned)v);
    else if (v < 0x10000) { b_u8(b, 0xfc); b_le(b, v, 2); }
    else if (v < 0x1000000) { b_u8(b, 0xfd); b_le(b, v, 3); }
    else { b_u8(b, 0xfe); b_le(b, v, 8); }
}
static void b_free(Buf* b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

static void put_le(uint8_t* p, uint64_t v, int n) { for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint64_t get_le(const uint8_t* p, int n) { uint64_t v = 0; for (int i = n - 1; i >= 0; i--) v = (v << 8) | p[i]; return v; }

// accoda un evento completo (header + corpo + CRC) a out; log_pos = fine dell'evento nel file
static void ev_append(Buf* out, uint8_t type, uint32_t ts, uint16_t flags, int64_t file_off,
                      const uint8_t* body, size_t bl) {
    size_t start = out->n;
    uint32_t size = (uint32_t)(HDR_LEN + bl + 4);
    b_le(out, ts, 4);
    b_u8(out, type);
    b_le(out, 1, 4);                                   // server_id: bl_server_id()
    b_le(out, size, 4);
    b_le(out, file_off ? (uint64_t)(file_off + (int64_t)size) : 0, 4);
    b_le(out, flags, 2);
    b_put(out, body, bl);
    b_le(out, crc32_ieee(0, out->p + start, out->n - start), 4);
}

uint32_t bl_server_id(void) { return 1; }

static void uuid_load(const char* data_dir);

// ── stato globale ──
static SvRwLock    g_lock = SV_RWLOCK_INIT;        // usato come mutex (sv_rw_wr): file, indice, mappa delle tabelle
static char        g_dir[640];                     // <data>/binlog ("" = motore senza cartella dati)
static atomic_bool g_on;
static int         g_fd = -1;
static int         g_num;                          // numero del file corrente
static atomic_llong g_end;                         // fine confermata del file corrente (i lettori leggono fin qui)
static atomic_int  g_cur;                          // numero del file corrente, per i lettori
static int64_t     g_max_size = (int64_t)1 << 30;  // rotazione a 1 GiB
void bl_set_max_size(int64_t n) { g_max_size = n > 4096 ? n : 4096; }   // per i test

static void file_name(int num, char* out, size_t n) { snprintf(out, n, "binlog.%06d", num); }
static void file_path(int num, char* out, size_t n) { snprintf(out, n, "%s" SV_PATH_SEP "binlog.%06d", g_dir, num); }

static int     g_first;                            // primo file dell'indice (i file vanno da g_first a g_num)
static int64_t g_pos;                              // fine del file corrente (sotto g_lock)

// ── Format Description Event: lunghezze dei post-header dei tipi 1..41 (come MySQL 8.0) ──
#define NTYPES 41
static const uint8_t k_post_hdr[NTYPES] = {
    56, 13, 0, 8, 0, 18, 0, 4, 4, 4, 4, 18, 0, 0, 57 + NTYPES, 0, 4, 26, 8, 0, 0, 0, 8, 8, 8, 2, 0, 0, 0,
    10, 10, 10, 42, 42, 0, 18, 52, 0, 10, 40, 0
};
static void fde_body(Buf* b, uint32_t ts) {
    char ver[50] = {0};
    b_le(b, 4, 2);
    snprintf(ver, sizeof(ver), "%s", SERVER_VERSION);
    b_put(b, ver, 50);
    b_le(b, ts, 4);
    b_u8(b, HDR_LEN);
    b_put(b, k_post_hdr, NTYPES);
    b_u8(b, 1);                                        // checksum: CRC32
}

static bool write_index_locked(void) {
    char p[700], tmp[720];
    snprintf(p, sizeof(p), "%s" SV_PATH_SEP "binlog.index", g_dir);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE* f = fopen(tmp, "w");
    if (!f) return false;
    for (int i = g_first; i <= g_num; i++) fprintf(f, "./binlog.%06d\n", i);
    return sv_fclose_replace(f, tmp, p);
}

// numeri del primo e dell'ultimo file nell'indice (0 se vuoto)
static void read_index(int* first, int* last) {
    char p[700], line[128];
    snprintf(p, sizeof(p), "%s" SV_PATH_SEP "binlog.index", g_dir);
    *first = *last = 0;
    FILE* f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        const char* d = strstr(line, "binlog.");
        if (!d) continue;
        int n = atoi(d + 7);
        if (n <= 0) continue;
        if (!*first || n < *first) *first = n;
        if (n > *last) *last = n;
    }
    fclose(f);
}

// apre il file num nuovo: magic + FDE, fsync, indice aggiornato. Sotto g_lock.
static bool start_file_locked(int num) {
    char p[700];
    file_path(num, p, sizeof(p));
    int fd = sv_open(p, SV_O_WRONLY | SV_O_CREAT | SV_O_TRUNC, 0644);
    if (fd < 0) return false;
    Buf b = {0}, body = {0};
    uint32_t now = (uint32_t)time(NULL);
    b_put(&b, "\xfe" "bin", 4);
    fde_body(&body, now);
    ev_append(&b, EV_FDE, now, 0, 4, body.p, body.n);
    bool ok = sv_write_full(fd, b.p, b.n) && sv_fsync(fd) == 0;
    int64_t end = (int64_t)b.n;
    b_free(&b); b_free(&body);
    if (!ok) { sv_close(fd); return false; }
    if (g_fd >= 0) sv_close(g_fd);
    g_fd = fd;
    g_num = num;
    if (!g_first) g_first = num;
    g_pos = end;
    if (!write_index_locked()) return false;
    atomic_store(&g_cur, num);
    atomic_store(&g_end, end);
    return true;
}

// chiude il file corrente con un ROTATE verso il successivo e apre quello. Sotto g_lock.
static bool rotate_locked(void) {
    char next[32];
    Buf b = {0}, body = {0};
    file_name(g_num + 1, next, sizeof(next));
    b_le(&body, 4, 8);
    b_put(&body, next, strlen(next));
    ev_append(&b, EV_ROTATE, (uint32_t)time(NULL), 0, g_pos, body.p, body.n);
    bool ok = sv_write_full(g_fd, b.p, b.n) && sv_fsync(g_fd) == 0;
    b_free(&b); b_free(&body);
    if (!ok) return false;
    return start_file_locked(g_num + 1);
}

static void marker_path(char* out, size_t n) { snprintf(out, n, "%s" SV_PATH_SEP "ON", g_dir); }

static bool enable_locked(void) {
    char m[700];
    int first, last;
    sv_mkdir(g_dir);
    read_index(&first, &last);
    g_first = first;
    if (!start_file_locked(last + 1)) return false;
    marker_path(m, sizeof(m));
    FILE* f = fopen(m, "w");
    if (!f) return false;
    fputs("1\n", f);
    if (fclose(f) != 0) return false;
    atomic_store(&g_on, true);
    return true;
}

bool bl_open(const char* data_dir) {
    char m[700];
    bool ok = true;
    sv_rw_wr(&g_lock);
    if (g_fd >= 0) { sv_close(g_fd); g_fd = -1; }
    atomic_store(&g_on, false);
    g_first = g_num = 0;
    if (data_dir && *data_dir) snprintf(g_dir, sizeof(g_dir), "%.600s" SV_PATH_SEP "binlog", data_dir);
    else g_dir[0] = '\0';
    uuid_load(data_dir);
    if (g_dir[0]) {
        marker_path(m, sizeof(m));
        FILE* f = fopen(m, "r");
        if (f) { fclose(f); ok = enable_locked(); }
        else { int last; read_index(&g_first, &last); g_num = last; }
    }
    sv_rw_wrunlock(&g_lock);
    return ok;
}

void bl_close(void) {
    sv_rw_wr(&g_lock);
    if (g_fd >= 0) { sv_fsync(g_fd); sv_close(g_fd); g_fd = -1; }
    atomic_store(&g_on, false);
    sv_rw_wrunlock(&g_lock);
}

bool bl_enabled(void) { return atomic_load_explicit(&g_on, memory_order_relaxed); }

bool bl_set_enabled(bool on, char* err, size_t errn) {
    char m[700];
    bool ok = true;
    sv_rw_wr(&g_lock);
    if (!g_dir[0]) {
        snprintf(err, errn, "log_bin needs a data directory");
        ok = false;
    } else if (on && !atomic_load(&g_on)) {
        if (!(ok = enable_locked())) snprintf(err, errn, "cannot create the binary log in %s", g_dir);
    } else if (!on && atomic_load(&g_on)) {
        atomic_store(&g_on, false);
        if (g_fd >= 0) { sv_fsync(g_fd); sv_close(g_fd); g_fd = -1; }
        marker_path(m, sizeof(m));
        remove(m);
    }
    sv_rw_wrunlock(&g_lock);
    return ok;
}

// ── tipi di colonna di MySQL nel binlog ──
enum {
    MT_TINY = 1, MT_SHORT = 2, MT_LONG = 3, MT_FLOAT = 4, MT_DOUBLE = 5, MT_LONGLONG = 8, MT_INT24 = 9,
    MT_DATE = 10, MT_YEAR = 13, MT_VARCHAR = 15, MT_TIMESTAMP2 = 17, MT_DATETIME2 = 18, MT_TIME2 = 19,
    MT_NEWDECIMAL = 246, MT_BLOB = 252, MT_STRING = 254
};

// come MySQL vede la colonna: tipo, metadati, larghezze. Dal tipo scritto (sqltype) quando c'è, così
// TINYINT / SMALLINT / TIMESTAMP / TIME / YEAR arrivano alla replica col loro tipo e non come INT o testo.
typedef struct { uint8_t type; uint8_t meta[2]; uint8_t nmeta; uint32_t max; int fsp, prec, scale; } ColMap;

static void sql_base(const Column* c, char* out, size_t n) {
    size_t i = 0;
    for (const char* p = c->sqltype; *p && *p != '(' && *p != ' ' && i + 1 < n; p++)
        out[i++] = (char)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p);
    out[i] = '\0';
}
static int sql_paren(const Column* c, int dflt) {
    const char* p = strchr(c->sqltype, '(');
    return p ? atoi(p + 1) : dflt;
}

static void col_map(const Column* c, ColMap* m) {
    char base[24];
    memset(m, 0, sizeof(*m));
    sql_base(c, base, sizeof(base));
    switch (c->type) {
    case SV_TYPE_INT:
        if (!strcmp(base, "tinyint") || !strcmp(base, "bool") || !strcmp(base, "boolean")) m->type = MT_TINY;
        else if (!strcmp(base, "smallint")) m->type = MT_SHORT;
        else if (!strcmp(base, "mediumint")) m->type = MT_INT24;
        else if (!strcmp(base, "year")) m->type = MT_YEAR;
        else m->type = MT_LONG;
        return;
    case SV_TYPE_BIGINT: m->type = MT_LONGLONG; return;
    case SV_TYPE_BOOL:   m->type = MT_TINY; return;
    case SV_TYPE_FLOAT:
        if (!strcmp(base, "float")) { m->type = MT_FLOAT; m->meta[0] = 4; }
        else { m->type = MT_DOUBLE; m->meta[0] = 8; }
        m->nmeta = 1;
        return;
    case SV_TYPE_DATE: m->type = MT_DATE; return;
    case SV_TYPE_DATETIME:
        m->fsp = sql_paren(c, 0);
        if (m->fsp < 0 || m->fsp > 6) m->fsp = 0;
        m->type = !strcmp(base, "timestamp") ? MT_TIMESTAMP2 : MT_DATETIME2;
        m->meta[0] = (uint8_t)m->fsp; m->nmeta = 1;
        return;
    case SV_TYPE_DECIMAL:
        if (c->decimal_prec > 0) { m->scale = c->decimal_prec - 1; m->prec = c->size > 0 ? c->size : 10; }
        else { m->prec = 10; m->scale = 0; }
        if (m->scale > 30) m->scale = 30;
        if (m->prec < m->scale + 1) m->prec = m->scale + 1;
        if (m->prec > 65) m->prec = 65;
        m->type = MT_NEWDECIMAL; m->meta[0] = (uint8_t)m->prec; m->meta[1] = (uint8_t)m->scale; m->nmeta = 2;
        return;
    case SV_TYPE_CHAR: {
        uint32_t mx = (uint32_t)(c->size > 0 ? c->size : 1) * (strstr(base, "binary") ? 1u : 4u);
        if (mx > 1020) mx = 1020;
        m->type = MT_STRING; m->max = mx;
        m->meta[0] = (uint8_t)(MT_STRING ^ ((mx & 0x300) >> 4)); m->meta[1] = (uint8_t)(mx & 0xff); m->nmeta = 2;
        return;
    }
    case SV_TYPE_VARCHAR: {
        if (!strcmp(base, "time")) {                   // TIME si conserva come testo "hh:mm:ss[.f]"
            m->fsp = sql_paren(c, 0);
            if (m->fsp < 0 || m->fsp > 6) m->fsp = 0;
            m->type = MT_TIME2; m->meta[0] = (uint8_t)m->fsp; m->nmeta = 1;
            return;
        }
        uint64_t mx = (uint64_t)(c->size > 0 ? c->size : 255) * (strstr(base, "binary") ? 1u : 4u);
        if (mx > 65535) mx = 65535;
        m->type = MT_VARCHAR; m->max = (uint32_t)mx;
        m->meta[0] = (uint8_t)(mx & 0xff); m->meta[1] = (uint8_t)(mx >> 8); m->nmeta = 2;
        return;
    }
    default: {   // TEXT, BLOB e il resto: BLOB con 1-4 byte di lunghezza
        int pl = !strncmp(base, "tiny", 4) ? 1 : !strncmp(base, "medium", 6) ? 3
               : (!strncmp(base, "long", 4) || !strcmp(base, "json")) ? 4 : 2;
        m->type = MT_BLOB; m->meta[0] = (uint8_t)pl; m->nmeta = 1;
        m->max = pl == 4 ? 0xffffffffu : (uint32_t)((1u << (8 * pl)) - 1);
        return;
    }
    }
}

// corpo di TABLE_MAP (post-header compreso)
static void table_map_body(Buf* b, uint64_t tid, const char* db, const TableSchema* ts) {
    size_t dl = strlen(db), tl = strlen(ts->name);
    int n = ts->num_columns;
    Buf meta = {0};
    b_le(b, tid, 6);
    b_le(b, 1, 2);                                     // flags: TM_BIT_LEN_EXACT_F
    b_u8(b, (unsigned)dl); b_put(b, db, dl + 1);
    b_u8(b, (unsigned)tl); b_put(b, ts->name, tl + 1);
    b_lenenc(b, (uint64_t)n);
    for (int i = 0; i < n; i++) {
        ColMap m;
        col_map(&ts->columns[i], &m);
        b_u8(b, m.type);
        b_put(&meta, m.meta, m.nmeta);
    }
    b_lenenc(b, meta.n);
    b_put(b, meta.p, meta.n);
    size_t nb = ((size_t)n + 7) / 8;
    b_need(b, nb);
    memset(b->p + b->n, 0, nb);
    for (int i = 0; i < n; i++) if (ts->columns[i].nullable) b->p[b->n + i / 8] |= (uint8_t)(1 << (i % 8));
    b->n += nb;
    b_free(&meta);
}

// ── valori ──
static int64_t v_i64(const Column* c, const Value* v) {
    switch (c->type) {
    case SV_TYPE_INT:    return v->int_val;
    case SV_TYPE_BIGINT: return v->bigint_val;
    case SV_TYPE_BOOL:   return v->bool_val ? 1 : 0;
    case SV_TYPE_FLOAT:  return (int64_t)v->float_val;
    default:             return v->str_val ? strtoll(v->str_val, NULL, 10) : 0;
    }
}
static double v_f64(const Column* c, const Value* v) {
    if (c->type == SV_TYPE_FLOAT) return v->float_val;
    if (c->type == SV_TYPE_INT || c->type == SV_TYPE_BIGINT || c->type == SV_TYPE_BOOL) return (double)v_i64(c, v);
    return v->str_val ? strtod(v->str_val, NULL) : 0;
}
static const char* v_str(const Column* c, const Value* v, char* tmp, size_t tn) {
    switch (c->type) {
    case SV_TYPE_INT: case SV_TYPE_BIGINT: case SV_TYPE_BOOL:
        snprintf(tmp, tn, "%lld", (long long)v_i64(c, v)); return tmp;
    case SV_TYPE_FLOAT: snprintf(tmp, tn, "%.17g", v->float_val); return tmp;
    default: return v->str_val ? v->str_val : "";
    }
}

// microsecondi dalla parte frazionaria ".ffffff" (p punta al '.'), troncati a fsp cifre
static uint32_t frac_us(const char* p, int fsp) {
    uint32_t us = 0;
    int k = 0;
    if (p && *p == '.') for (p++; k < 6 && *p >= '0' && *p <= '9'; p++, k++) us = us * 10 + (uint32_t)(*p - '0');
    for (; k < 6; k++) us *= 10;
    static const uint32_t div[7] = {1000000, 100000, 10000, 1000, 100, 10, 1};
    return us / div[fsp] * div[fsp];
}
static void put_frac(Buf* b, uint32_t us, int fsp) {
    if (fsp >= 5) b_be(b, us, 3);
    else if (fsp >= 3) b_be(b, us / 100, 2);
    else if (fsp >= 1) b_be(b, us / 10000, 1);
}
static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// DECIMAL in formato binario di MySQL (decimal2bin): gruppi di 9 cifre in 4 byte, big-endian
static void put_decimal(Buf* b, const char* s, int prec, int scale) {
    static const int dig2bytes[10] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 4};
    char ip[80], fp[40];
    int il = 0, fl = 0, intg = prec - scale;
    bool neg = false;
    while (*s == ' ') s++;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    while (*s == '0' && s[1] >= '0' && s[1] <= '9') s++;
    for (; *s >= '0' && *s <= '9'; s++) if (il < (int)sizeof(ip) - 1) ip[il++] = *s;
    if (*s == '.') for (s++; *s >= '0' && *s <= '9'; s++) if (fl < scale) fp[fl++] = *s;
    // cifre intere allineate a destra su intg, frazionarie a sinistra su scale
    char digits[112];
    int off = intg - il;
    for (int i = 0; i < intg; i++) digits[i] = (i - off >= 0 && i - off < il) ? ip[i - off] : '0';
    for (int i = 0; i < scale; i++) digits[intg + i] = i < fl ? fp[i] : '0';
    size_t start = b->n;
    int pos = 0;
    int groups[4] = {intg % 9, intg / 9, scale / 9, scale % 9};
    for (int part = 0; part < 4; part++) {
        int cnt = (part == 1 || part == 2) ? groups[part] : 1;
        int nd = (part == 1 || part == 2) ? 9 : groups[part];
        for (int g = 0; g < cnt && nd > 0; g++) {
            uint32_t v = 0;
            for (int k = 0; k < nd; k++) v = v * 10 + (uint32_t)(digits[pos++] - '0');
            b_be(b, v, nd == 9 ? 4 : dig2bytes[nd]);
        }
    }
    bool zero = true;
    for (int i = 0; i < intg + scale; i++) if (digits[i] != '0') zero = false;
    if (neg && !zero) for (size_t i = start; i < b->n; i++) b->p[i] ^= 0xff;
    if (b->n > start) b->p[start] ^= 0x80;
}

static void put_text(Buf* b, const char* s, uint32_t max, int pl) {
    size_t n = strlen(s);
    char* d = NULL;
    if (sv_bin_has(s, n)) { d = sv_malloc(n); n = sv_bin_decode(s, n, d); s = d; }   // byte veri, non C0 80
    if (n > max) n = max;                              // più lungo della colonna di MySQL: troncato
    b_le(b, n, pl);
    b_put(b, s, n);
    free(d);
}

static void put_value(Buf* b, const Column* c, const Value* v) {
    ColMap m;
    char tmp[64];
    col_map(c, &m);
    switch (m.type) {
    case MT_TINY:     b_le(b, (uint64_t)v_i64(c, v), 1); break;
    case MT_SHORT:    b_le(b, (uint64_t)v_i64(c, v), 2); break;
    case MT_INT24:    b_le(b, (uint64_t)v_i64(c, v), 3); break;
    case MT_LONG:     b_le(b, (uint64_t)v_i64(c, v), 4); break;
    case MT_LONGLONG: b_le(b, (uint64_t)v_i64(c, v), 8); break;
    case MT_YEAR: { int64_t y = v_i64(c, v); b_u8(b, y >= 1901 ? (unsigned)(y - 1900) : 0); break; }
    case MT_FLOAT:  { float f = (float)v_f64(c, v); uint32_t u; memcpy(&u, &f, 4); b_le(b, u, 4); break; }
    case MT_DOUBLE: { double d = v_f64(c, v); uint64_t u; memcpy(&u, &d, 8); b_le(b, u, 8); break; }
    case MT_DATE: {
        int y = 0, mo = 0, d = 0;
        sscanf(v_str(c, v, tmp, sizeof(tmp)), "%d-%d-%d", &y, &mo, &d);
        b_le(b, (uint64_t)(d | mo << 5 | y << 9), 3);
        break;
    }
    case MT_DATETIME2: case MT_TIMESTAMP2: {
        const char* s = v_str(c, v, tmp, sizeof(tmp));
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
        sscanf(s, "%d-%d-%d%*[ T]%d:%d:%d", &y, &mo, &d, &h, &mi, &se);
        const char* dot = strchr(s, '.');
        uint32_t us = frac_us(dot, m.fsp);
        if (m.type == MT_TIMESTAMP2) {
            int64_t t = y ? days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se : 0;
            b_be(b, (uint64_t)(t > 0 ? t : 0), 4);
        } else {
            uint64_t ym = (uint64_t)(y * 13 + mo);
            uint64_t packed = (ym << 22 | (uint64_t)d << 17 | (uint64_t)h << 12 | (uint64_t)mi << 6 | (uint64_t)se) + 0x8000000000ull;
            b_be(b, packed, 5);
        }
        put_frac(b, us, m.fsp);
        break;
    }
    case MT_TIME2: {
        const char* s = v_str(c, v, tmp, sizeof(tmp));
        bool neg = *s == '-';
        int h = 0, mi = 0, se = 0;
        sscanf(s + neg, "%d:%d:%d", &h, &mi, &se);
        uint32_t us = frac_us(strchr(s, '.'), m.fsp);
        int64_t ip = (int64_t)h << 12 | mi << 6 | se;
        if (m.fsp >= 5) {
            int64_t p = (ip << 24) + us;
            b_be(b, (uint64_t)((neg ? -p : p) + 0x800000000000ll), 6);
        } else if (m.fsp >= 1) {
            int64_t f = m.fsp >= 3 ? us / 100 : us / 10000;
            int64_t p = (ip << (m.fsp >= 3 ? 16 : 8)) + f;   // parte intera e frazione come un solo numero
            if (neg) p = -p;
            b_be(b, (uint64_t)(p + (m.fsp >= 3 ? 0x800000ll << 16 : 0x800000ll << 8)), m.fsp >= 3 ? 5 : 4);
        } else b_be(b, (uint64_t)((neg ? -ip : ip) + 0x800000), 3);
        break;
    }
    case MT_NEWDECIMAL: put_decimal(b, v_str(c, v, tmp, sizeof(tmp)), m.prec, m.scale); break;
    case MT_STRING:  put_text(b, v_str(c, v, tmp, sizeof(tmp)), m.max, m.max < 256 ? 1 : 2); break;
    case MT_VARCHAR: put_text(b, v_str(c, v, tmp, sizeof(tmp)), m.max, m.max < 256 ? 1 : 2); break;
    default:         put_text(b, v_str(c, v, tmp, sizeof(tmp)), m.max, m.meta[0]); break;
    }
}

// immagine di una riga: bitmap dei NULL (tutte le colonne presenti) poi i valori non NULL
static void row_image(Buf* b, const TableSchema* ts, const Tuple* t) {
    int n = ts->num_columns;
    size_t nb = ((size_t)n + 7) / 8, at = b->n;
    b_need(b, nb);
    memset(b->p + at, 0, nb);
    b->n += nb;
    for (int i = 0; i < n; i++) {
        bool null = i >= t->num_values || t->values[i].is_null;
        if (null) { b->p[at + i / 8] |= (uint8_t)(1 << (i % 8)); continue; }
        put_value(b, &ts->columns[i], &t->values[i]);
    }
}

// ── transazione: eventi in attesa del COMMIT ──
// record nel buffer: [tipo u8][lunghezza corpo u32][corpo]. Gli offset nel file si conoscono solo al commit.
#define REC_HDR 5
typedef struct { char db[SV_MAX_NAME_LEN]; char name[SV_MAX_NAME_LEN]; uint64_t tid; size_t off; } BlMap;
typedef struct { size_t off; BlLive e; } LvRec;    // off: ev.n prima della riga (per i savepoint)
struct BlTx {
    Buf      ev;
    LvRec*   lv;
    int      nlv, caplv;
    BlMap*   maps;
    int      nmaps, capmaps;
    size_t   last;          // record ROWS aperto a cui accodare righe (SIZE_MAX: nessuno)
    uint64_t last_tid;
    uint8_t  last_type;
};
static atomic_ullong g_next_tid = 1;

static size_t rec_begin(BlTx* tx, uint8_t type) {
    size_t at = tx->ev.n;
    b_u8(&tx->ev, type);
    b_le(&tx->ev, 0, 4);
    return at;
}
static void rec_end(BlTx* tx, size_t at) { put_le(tx->ev.p + at + 1, tx->ev.n - at - REC_HDR, 4); }

static uint64_t tx_map(BlTx* tx, const char* db, const TableSchema* ts) {
    for (int i = 0; i < tx->nmaps; i++)
        if (!strcmp(tx->maps[i].name, ts->name) && !strcmp(tx->maps[i].db, db)) return tx->maps[i].tid;
    if (tx->nmaps == tx->capmaps) {
        int nc = tx->capmaps ? tx->capmaps * 2 : 4;
        BlMap* nm = realloc(tx->maps, sizeof(BlMap) * (size_t)nc);
        if (!nm) return 0;
        tx->maps = nm; tx->capmaps = nc;
    }
    BlMap* m = &tx->maps[tx->nmaps++];
    snprintf(m->db, sizeof(m->db), "%s", db);
    snprintf(m->name, sizeof(m->name), "%s", ts->name);
    m->tid = atomic_fetch_add(&g_next_tid, 1) & 0xffffffffffffull;
    if (!m->tid) m->tid = atomic_fetch_add(&g_next_tid, 1);
    m->off = rec_begin(tx, EV_TABLE_MAP);
    table_map_body(&tx->ev, m->tid, db, ts);
    rec_end(tx, m->off);
    tx->last = SIZE_MAX;                               // un ROWS non attraversa un TABLE_MAP
    return m->tid;
}

// ── N1: eventi per riga ──
static atomic_int  g_live_n;
static SvRwLock    g_live_lock = SV_RWLOCK_INIT;   // usato come mutex: l'anello
#define LIVE_RING 512
static BlLive      g_ring[LIVE_RING];
static uint64_t    g_live_last;                    // seq dell'ultimo evento (sotto g_live_lock)

bool bl_collecting(void) { return bl_enabled() || atomic_load_explicit(&g_live_n, memory_order_relaxed) > 0; }
void bl_live_listen(int delta) { atomic_fetch_add(&g_live_n, delta); }
uint64_t bl_live_seq(void) { sv_rw_wr(&g_live_lock); uint64_t s = g_live_last; sv_rw_wrunlock(&g_live_lock); return s; }

int bl_live_read(uint64_t* from, BlLive* out, int max) {
    sv_rw_wr(&g_live_lock);
    int n = 0;
    if (g_live_last > *from + LIVE_RING) { *from = g_live_last; n = -1; }
    else
        for (; *from < g_live_last && n < max; n++) out[n] = g_ring[++*from % LIVE_RING];
    sv_rw_wrunlock(&g_live_lock);
    return n;
}

// colonne della chiave: PRIMARY KEY, poi le colonne primary_key, poi la prima UNIQUE su colonne tutte NOT NULL
static int key_cols(const TableSchema* ts, int* cols) {
    for (int i = 0; i < ts->num_constraints; i++)
        if (ts->constraints[i].kind == CONS_PRIMARY) {
            for (int k = 0; k < ts->constraints[i].ncols; k++) cols[k] = ts->constraints[i].cols[k];
            return ts->constraints[i].ncols;
        }
    int n = 0;
    for (int c = 0; c < ts->num_columns && n < SV_MAX_KEY_COLS; c++) if (ts->columns[c].primary_key) cols[n++] = c;
    if (n) return n;
    for (int i = 0; i < ts->num_constraints; i++) {
        const Constraint* k = &ts->constraints[i];
        if (k->kind != CONS_UNIQUE || !k->ncols) continue;
        bool nn = true;
        for (int j = 0; j < k->ncols; j++) nn = nn && k->cols[j] < ts->num_columns && !ts->columns[k->cols[j]].nullable;
        if (!nn) continue;
        for (int j = 0; j < k->ncols; j++) cols[j] = k->cols[j];
        return k->ncols;
    }
    for (int c = 0; c < ts->num_columns; c++)       // UNIQUE di colonna
        if (ts->columns[c].unique && !ts->columns[c].nullable) { cols[0] = c; return 1; }
    return 0;
}

// chiave della riga in out; false se la tabella non ne ha o non entra (allora l'evento è 'T')
// shortcut: un valore con "," dentro rende ambigua la chiave composta; servirebbe un escape se un sito lo chiede
static bool row_key(const TableSchema* ts, const Tuple* t, char* out, size_t on) {
    int cols[SV_MAX_KEY_COLS];
    int n = t ? key_cols(ts, cols) : 0;
    if (!n) return false;
    size_t l = 0;
    out[0] = '\0';
    for (int k = 0; k < n; k++) {
        if (cols[k] >= ts->num_columns || cols[k] >= t->num_values) return false;
        char v[256];
        Value* val = &t->values[cols[k]];
        if (val->is_null) snprintf(v, sizeof(v), "NULL");
        else value_to_string(val, ts->columns[cols[k]].type, v, sizeof(v));
        int w = snprintf(out + l, on - l, "%s%s", k ? "," : "", v);
        if (w < 0 || (size_t)w >= on - l) return false;
        l += (size_t)w;
    }
    return true;
}

static void lv_add(BlTx* tx, size_t off, char op, const char* db, const TableSchema* ts, const Tuple* t) {
    if (tx->nlv == tx->caplv) {
        int nc = tx->caplv ? tx->caplv * 2 : 8;
        LvRec* nl = realloc(tx->lv, sizeof(LvRec) * (size_t)nc);
        if (!nl) return;
        tx->lv = nl; tx->caplv = nc;
    }
    LvRec* r = &tx->lv[tx->nlv++];
    memset(r, 0, sizeof(*r));
    r->off = off;
    r->e.op = row_key(ts, t, r->e.key, sizeof(r->e.key)) ? op : 'T';
    if (r->e.op == 'T') r->e.key[0] = '\0';
    snprintf(r->e.db, sizeof(r->e.db), "%s", db);
    snprintf(r->e.table, sizeof(r->e.table), "%s", ts->name);
}

static void lv_row(BlTx* tx, size_t off, const char* db, const TableSchema* ts, uint8_t type, const Tuple* newt, const Tuple* oldt) {
    if (type == EV_WRITE_ROWS) { lv_add(tx, off, 'I', db, ts, newt); return; }
    if (type == EV_DELETE_ROWS) { lv_add(tx, off, 'D', db, ts, oldt); return; }
    char a[128], b[128];                               // UPDATE che cambia la chiave: via la vecchia, arriva la nuova
    if (oldt != newt && row_key(ts, oldt, a, sizeof(a)) && row_key(ts, newt, b, sizeof(b)) && strcmp(a, b)) {
        lv_add(tx, off, 'D', db, ts, oldt);
        lv_add(tx, off, 'I', db, ts, newt);
    } else lv_add(tx, off, 'U', db, ts, newt);
}

// le righe confermate vanno nell'anello (una tabella senza chiave: un solo 'T' per transazione)
static void lv_publish(BlTx* tx) {
    if (!tx->nlv) return;
    sv_rw_wr(&g_live_lock);
    for (int i = 0; i < tx->nlv; i++) {
        BlLive* e = &tx->lv[i].e;
        bool dup = false;
        for (int j = 0; e->op == 'T' && j < i && !dup; j++)
            dup = tx->lv[j].e.op == 'T' && !strcmp(tx->lv[j].e.table, e->table) && !strcmp(tx->lv[j].e.db, e->db);
        if (dup) continue;
        e->seq = ++g_live_last;
        g_ring[e->seq % LIVE_RING] = *e;
    }
    sv_rw_wrunlock(&g_live_lock);
    tx->nlv = 0;
}

void bl_row(BlTx** txp, const char* db, const TableSchema* ts, uint8_t logtype, const Tuple* newt, const Tuple* oldt) {
    if (!bl_collecting() || !txp || !ts) return;
    uint8_t type;
    if (logtype == LOG_INSERT) { type = EV_WRITE_ROWS; if (!newt) return; }
    else if (logtype == LOG_DELETE) { type = EV_DELETE_ROWS; if (!oldt) oldt = newt; if (!oldt) return; }
    else if (logtype == LOG_UPDATE || logtype == LOG_UPDATE_MOVE) {
        type = EV_UPDATE_ROWS;
        if (!newt) return;
        if (!oldt) oldt = newt;
    } else return;
    if (!*txp) {
        BlTx* t = calloc(1, sizeof(BlTx));
        if (!t) return;
        t->last = SIZE_MAX;
        *txp = t;
    }
    BlTx* tx = *txp;
    if (!db) db = "";
    uint64_t tid = tx_map(tx, db, ts);
    if (!tid) return;
    int n = ts->num_columns;
    size_t nb = ((size_t)n + 7) / 8;
    if (tx->last == SIZE_MAX || tx->last_tid != tid || tx->last_type != type ||
        tx->ev.n - tx->last > MERGE_LIMIT) {
        tx->last = rec_begin(tx, type);
        tx->last_tid = tid;
        tx->last_type = type;
        b_le(&tx->ev, tid, 6);
        b_le(&tx->ev, 0, 2);                           // flags (STMT_END_F all'ultimo, al commit)
        b_le(&tx->ev, 2, 2);                           // extra data: solo la lunghezza
        b_lenenc(&tx->ev, (uint64_t)n);
        for (int k = 0; k < (type == EV_UPDATE_ROWS ? 2 : 1); k++) {
            b_need(&tx->ev, nb);
            memset(tx->ev.p + tx->ev.n, 0xff, nb);     // tutte le colonne presenti
            if (n % 8) tx->ev.p[tx->ev.n + nb - 1] = (uint8_t)((1u << (n % 8)) - 1);
            tx->ev.n += nb;
        }
    }
    if (atomic_load_explicit(&g_live_n, memory_order_relaxed) > 0) lv_row(tx, tx->ev.n, db, ts, type, newt, oldt);
    if (type == EV_WRITE_ROWS) row_image(&tx->ev, ts, newt);
    else if (type == EV_DELETE_ROWS) row_image(&tx->ev, ts, oldt);
    else { row_image(&tx->ev, ts, oldt); row_image(&tx->ev, ts, newt); }
    rec_end(tx, tx->last);
}

// segno per ROLLBACK TO SAVEPOINT: chiude il ROWS aperto, così il segno cade sul confine di un record
size_t bl_tx_mark(BlTx* tx) {
    if (!tx) return 0;
    tx->last = SIZE_MAX;
    return tx->ev.n;
}

void bl_tx_truncate(BlTx* tx, size_t mark) {
    if (!tx || mark >= tx->ev.n) return;
    tx->ev.n = mark;
    while (tx->nmaps && tx->maps[tx->nmaps - 1].off >= mark) tx->nmaps--;
    while (tx->nlv && tx->lv[tx->nlv - 1].off >= mark) tx->nlv--;
    tx->last = SIZE_MAX;
}

void bl_tx_free(BlTx* tx) {
    if (!tx) return;
    b_free(&tx->ev);
    free(tx->maps);
    free(tx->lv);
    free(tx);
}

static void query_body(Buf* b, const char* db, const char* sql, size_t len) {
    size_t dl = db ? strlen(db) : 0;
    if (dl > 64) dl = 64;
    Buf sv = {0};
    b_u8(&sv, 0); b_le(&sv, 0, 4);                     // Q_FLAGS2_CODE
    b_u8(&sv, 1); b_le(&sv, 0, 8);                     // Q_SQL_MODE_CODE
    b_u8(&sv, 6); b_u8(&sv, 3); b_put(&sv, "std", 3);  // Q_CATALOG_NZ_CODE
    b_u8(&sv, 4); b_le(&sv, 255, 2); b_le(&sv, 255, 2); b_le(&sv, 255, 2);   // Q_CHARSET_CODE: utf8mb4
    b_le(b, 1, 4);                                     // thread id
    b_le(b, 0, 4);                                     // exec time
    b_u8(b, (unsigned)dl);
    b_le(b, 0, 2);                                     // error code
    b_le(b, sv.n, 2);
    b_put(b, sv.p, sv.n);
    b_put(b, db ? db : "", dl);
    b_u8(b, 0);
    b_put(b, sql, len);
    b_free(&sv);
}

// scrive out (eventi già con log_pos) in coda al file corrente; ruota oltre la soglia. Sotto g_lock.
static bool flush_locked(Buf* out) {
    if (g_fd < 0) return false;
    if (!sv_write_full(g_fd, out->p, out->n) || sv_fsync(g_fd) != 0) {
        if (sv_ftruncate(g_fd, g_pos) != 0) { /* il file resta più lungo: lo copre g_end */ }                     // niente eventi a metà nel file
        sv_lseek(g_fd, g_pos, SEEK_SET);
        return false;
    }
    g_pos += (int64_t)out->n;
    atomic_store(&g_end, g_pos);
    if (g_pos >= g_max_size) return rotate_locked();
    return true;
}

bool bl_tx_commit(BlTx* tx, uint64_t xid) {
    if (!tx || !tx->ev.n) return true;
    bool ok = true;
    sv_rw_wr(&g_lock);
    if (atomic_load(&g_on) && g_fd >= 0) {
        Buf out = {0}, body = {0};
        uint32_t now = (uint32_t)time(NULL);
        query_body(&body, "", "BEGIN", 5);
        ev_append(&out, EV_QUERY, now, 0, g_pos, body.p, body.n);
        // ultimo ROWS: STMT_END_F
        size_t last_rows = SIZE_MAX;
        for (size_t at = 0; at < tx->ev.n; at += REC_HDR + get_le(tx->ev.p + at + 1, 4))
            if (tx->ev.p[at] != EV_TABLE_MAP) last_rows = at;
        if (last_rows != SIZE_MAX) put_le(tx->ev.p + last_rows + REC_HDR + 6, STMT_END_F, 2);
        for (size_t at = 0; at < tx->ev.n;) {
            uint8_t type = tx->ev.p[at];
            size_t bl = (size_t)get_le(tx->ev.p + at + 1, 4);
            ev_append(&out, type, now, 0, g_pos + (int64_t)out.n, tx->ev.p + at + REC_HDR, bl);
            at += REC_HDR + bl;
        }
        body.n = 0;
        b_le(&body, xid, 8);
        ev_append(&out, EV_XID, now, 0, g_pos + (int64_t)out.n, body.p, body.n);
        ok = flush_locked(&out);
        b_free(&out); b_free(&body);
    }
    sv_rw_wrunlock(&g_lock);
    lv_publish(tx);
    tx->ev.n = 0;
    tx->nmaps = 0;
    tx->last = SIZE_MAX;
    return ok;
}

bool bl_query(const char* db, const char* sql, size_t len) {
    if (!bl_enabled()) return true;
    bool ok = true;
    sv_rw_wr(&g_lock);
    if (atomic_load(&g_on) && g_fd >= 0) {
        Buf out = {0}, body = {0};
        uint32_t now = (uint32_t)time(NULL);
        query_body(&body, db, sql, len);
        ev_append(&out, EV_QUERY, now, 0, g_pos, body.p, body.n);
        ok = flush_locked(&out);
        b_free(&out); b_free(&body);
    }
    sv_rw_wrunlock(&g_lock);
    return ok;
}

// ── lettura ──
static int file_num(const char* name) {
    const char* d = strstr(name ? name : "", "binlog.");
    return d ? atoi(d + 7) : 0;
}

// fine leggibile del file num: la fine confermata se è il file corrente, altrimenti la sua dimensione
static int64_t file_limit(int num, int fd) {
    int c1 = atomic_load(&g_cur);
    int64_t e = atomic_load(&g_end);
    int c2 = atomic_load(&g_cur);
    if (c1 == num && c2 == num && atomic_load(&g_on)) return e;
    if (fd >= 0) return sv_lseek(fd, 0, SEEK_END);
    char p[700];
    file_path(num, p, sizeof(p));
    int f = sv_open(p, SV_O_RDONLY, 0);
    if (f < 0) return -1;
    int64_t sz = sv_lseek(f, 0, SEEK_END);
    sv_close(f);
    return sz;
}

int bl_list(BlFile* out, int max) {
    int n = 0;
    sv_rw_wr(&g_lock);
    int first = g_first, last = g_num;
    sv_rw_wrunlock(&g_lock);
    for (int i = first; i && i <= last && n < max; i++) {
        int64_t sz = file_limit(i, -1);
        if (sz < 0) continue;
        file_name(i, out[n].name, sizeof(out[n].name));
        out[n].size = sz;
        n++;
    }
    return n;
}

bool bl_status(char* file, size_t fn, int64_t* pos) {
    if (!bl_enabled()) return false;
    sv_rw_wr(&g_lock);
    file_name(g_num, file, fn);
    *pos = g_pos;
    sv_rw_wrunlock(&g_lock);
    return true;
}

// cancella i file sotto stop (mai il corrente); g_first avanza fin dove la cancellazione è riuscita. Sotto g_lock.
static bool purge_below_locked(int stop, char* err, size_t errn) {
    char p[700];
    while (g_first < stop && g_first < g_num) {
        file_path(g_first, p, sizeof(p));
        if (remove(p) != 0 && errno != ENOENT) { snprintf(err, errn, "Cannot remove binlog.%06d (file in use?)", g_first); break; }
        g_first++;
    }
    if (!write_index_locked() && !*err) snprintf(err, errn, "Cannot rewrite binlog.index");
    return !*err;
}

// PURGE BINARY LOGS TO 'file' | BEFORE before_us (to NULL). Il file corrente non si tocca mai.
bool bl_purge(const char* to, int64_t before_us, char* err, size_t errn) {
    *err = 0;
    if (!bl_enabled()) { snprintf(err, errn, "You are not using binary logging"); return false; }
    sv_rw_wr(&g_lock);
    int stop = g_first;
    if (to) {
        int n = file_num(to);
        char want[32];
        file_name(n, want, sizeof(want));
        if (!strncmp(to, "./", 2)) to += 2;
        if (n < g_first || n > g_num || strcmp(to, want)) {
            sv_rw_wrunlock(&g_lock);
            snprintf(err, errn, "Target log not found in binlog index");
            return false;
        }
        stop = n;
    } else {
        char p[700];
        struct stat st;
        for (stop = g_first; stop < g_num; stop++) {   // il primo file scritto a o dopo before resta
            file_path(stop, p, sizeof(p));
            if (stat(p, &st) == 0 && (int64_t)st.st_mtime * 1000000 >= before_us) break;
        }
    }
    bool ok = purge_below_locked(stop, err, errn);
    sv_rw_wrunlock(&g_lock);
    return ok;
}

// RESET MASTER: tutti i file via, si riparte da binlog.000001.
bool bl_reset(char* err, size_t errn) {
    *err = 0;
    if (!bl_enabled()) { snprintf(err, errn, "You are not using binary logging"); return false; }
    sv_rw_wr(&g_lock);
    bool ok = purge_below_locked(g_num, err, errn);
    if (ok) {
        char p[700];
        if (g_fd >= 0) { sv_close(g_fd); g_fd = -1; }
        file_path(g_num, p, sizeof(p));
        remove(p);
        g_first = 0;
        if (!start_file_locked(1)) {               // senza un file aperto il binlog non può continuare
            atomic_store(&g_on, false);
            snprintf(err, errn, "Cannot start binlog.000001: binary logging disabled");
            ok = false;
        }
    }
    sv_rw_wrunlock(&g_lock);
    return ok;
}

struct BlReader {
    int      num, fd;
    int64_t  pos;
    bool     follow, rotated;
    uint8_t* buf;
    uint32_t cap;
    char     name[32];
};

BlReader* bl_reader_open(const char* file, int64_t pos, bool follow) {
    int num = file_num(file);
    if (num <= 0) return NULL;
    char p[700];
    file_path(num, p, sizeof(p));
    int fd = sv_open(p, SV_O_RDONLY, 0);
    if (fd < 0) return NULL;
    BlReader* r = calloc(1, sizeof(BlReader));
    if (!r) { sv_close(fd); return NULL; }
    r->num = num; r->fd = fd; r->pos = pos < 4 ? 4 : pos; r->follow = follow;
    file_name(num, r->name, sizeof(r->name));
    return r;
}

const char* bl_reader_file(const BlReader* r) { return r->name; }
int64_t bl_reader_pos(const BlReader* r) { return r->pos; }

void bl_reader_close(BlReader* r) {
    if (!r) return;
    if (r->fd >= 0) sv_close(r->fd);
    free(r->buf);
    free(r);
}

static bool reader_switch(BlReader* r) {
    char p[700];
    file_path(r->num + 1, p, sizeof(p));
    int fd = sv_open(p, SV_O_RDONLY, 0);
    if (fd < 0) return false;
    sv_close(r->fd);
    r->fd = fd;
    r->num++;
    r->pos = 4;
    file_name(r->num, r->name, sizeof(r->name));
    return true;
}

int bl_reader_next(BlReader* r, const uint8_t** ev, uint32_t* len, int wait_ms) {
    for (int waited = 0;;) {
        int64_t lim = file_limit(r->num, r->fd);
        if (lim < 0) return -1;
        if (r->pos + HDR_LEN <= lim) {
            uint8_t h[HDR_LEN];
            if (sv_pread(r->fd, h, HDR_LEN, r->pos) != HDR_LEN) return -1;
            uint32_t size = (uint32_t)get_le(h + 9, 4);
            if (size < HDR_LEN + 4 || size > (1u << 30)) return -1;
            if (r->pos + size <= lim) {
                if (size > r->cap) {
                    uint8_t* nb = realloc(r->buf, size);
                    if (!nb) return -1;
                    r->buf = nb; r->cap = size;
                }
                if (sv_pread(r->fd, r->buf, size, r->pos) != (ssize_t)size) return -1;
                r->pos += size;
                *ev = r->buf;
                *len = size;
                if (r->buf[4] == EV_ROTATE) r->rotated = true;  // si consegna; il prossimo viene dal file nuovo
                return 1;
            }
        }
        // fine dei dati: dopo il ROTATE (o se il file non è più il corrente) si passa al successivo
        if (r->follow && (r->rotated || atomic_load(&g_cur) > r->num) && reader_switch(r)) { r->rotated = false; continue; }
        if (!r->follow || waited >= wait_ms) return 0;
        sv_sleep_ms(5);
        waited += 5;
    }
}

const char* bl_event_name(uint8_t type) {
    switch (type) {
    case EV_QUERY:       return "Query";
    case EV_ROTATE:      return "Rotate";
    case EV_FDE:         return "Format_desc";
    case EV_XID:         return "Xid";
    case EV_TABLE_MAP:   return "Table_map";
    case EV_WRITE_ROWS:  return "Write_rows";
    case EV_UPDATE_ROWS: return "Update_rows";
    case EV_DELETE_ROWS: return "Delete_rows";
    case EV_HEARTBEAT:   return "Heartbeat";
    default:             return "Unknown";
    }
}

void bl_event_info(const uint8_t* ev, uint32_t len, char* out, size_t on) {
    const uint8_t* b = ev + HDR_LEN;
    size_t bl = len >= HDR_LEN + 4 ? len - HDR_LEN - 4 : 0;
    out[0] = '\0';
    switch (len >= HDR_LEN ? ev[4] : 0) {
    case EV_FDE:
        if (bl >= 52) snprintf(out, on, "Server ver: %.50s, Binlog ver: %u", (const char*)b + 2, (unsigned)get_le(b, 2));
        break;
    case EV_ROTATE:
        if (bl >= 8) snprintf(out, on, "%.*s;pos=%llu", (int)(bl - 8), (const char*)b + 8, (unsigned long long)get_le(b, 8));
        break;
    case EV_XID:
        if (bl >= 8) snprintf(out, on, "COMMIT /* xid=%llu */", (unsigned long long)get_le(b, 8));
        break;
    case EV_QUERY: {
        if (bl < 13) break;
        size_t dl = b[8], svl = (size_t)get_le(b + 11, 2);
        size_t qo = 13 + svl + dl + 1;
        if (qo > bl) break;
        if (dl) snprintf(out, on, "use `%.*s`; %.*s", (int)dl, (const char*)b + 13 + svl, (int)(bl - qo), (const char*)b + qo);
        else snprintf(out, on, "%.*s", (int)(bl - qo), (const char*)b + qo);
        break;
    }
    case EV_TABLE_MAP: {
        if (bl < 10) break;
        size_t dl = b[8];
        if (9 + dl + 2 > bl) break;
        size_t tl = b[9 + dl + 1];
        if (9 + dl + 2 + tl > bl) break;
        snprintf(out, on, "table_id: %llu (%.*s.%.*s)", (unsigned long long)get_le(b, 6),
                 (int)dl, (const char*)b + 9, (int)tl, (const char*)b + 9 + dl + 2);
        break;
    }
    case EV_WRITE_ROWS: case EV_UPDATE_ROWS: case EV_DELETE_ROWS:
        if (bl >= 8) snprintf(out, on, "table_id: %llu%s", (unsigned long long)get_le(b, 6),
                              (get_le(b + 6, 2) & STMT_END_F) ? " flags: STMT_END_F" : "");
        break;
    }
}

// ── COM_BINLOG_DUMP: eventi costruiti al volo, non presenti nel file ──
// ROTATE artificiale (ts 0, log_pos 0, LOG_EVENT_ARTIFICIAL_F): dice alla replica da quale file:pos si parte
uint32_t bl_make_rotate(const char* file, int64_t pos, uint8_t* out, size_t cap) {
    Buf b = {0}, body = {0};
    b_le(&body, (uint64_t)(pos < 4 ? 4 : pos), 8);
    b_put(&body, file, strlen(file));
    ev_append(&b, EV_ROTATE, 0, ARTIFICIAL_F, 0, body.p, body.n);
    uint32_t n = b.n <= cap ? (uint32_t)b.n : 0;
    if (n) memcpy(out, b.p, n);
    b_free(&b); b_free(&body);
    return n;
}

// HEARTBEAT (tipo 27) nei silenzi: corpo = nome del file, log_pos = posizione corrente (come MySQL: ts 0, flag 0)
uint32_t bl_make_heartbeat(const char* file, int64_t pos, uint8_t* out, size_t cap) {
    Buf b = {0};
    ev_append(&b, EV_HEARTBEAT, 0, 0, 0, (const uint8_t*)file, strlen(file));
    uint32_t n = b.n <= cap ? (uint32_t)b.n : 0;
    if (n) { memcpy(out, b.p, n); put_le(out + 13, (uint64_t)pos, 4); bl_event_recrc(out, n); }
    b_free(&b);
    return n;
}

// log_pos = 0 e CRC rifatto: l'FDE mandato a una replica che parte oltre la posizione 4
void bl_event_zero_logpos(uint8_t* ev, uint32_t len) {
    if (len < HDR_LEN + 4) return;
    put_le(ev + 13, 0, 4);
    bl_event_recrc(ev, len);
}

bool bl_event_crc_ok(const uint8_t* ev, uint32_t len) {
    if (len < HDR_LEN + 4) return false;
    uint32_t c = (uint32_t)ev[len - 4] | (uint32_t)ev[len - 3] << 8 | (uint32_t)ev[len - 2] << 16 | (uint32_t)ev[len - 1] << 24;
    return c == crc32_ieee(0, ev, len - 4);
}

void bl_event_recrc(uint8_t* ev, uint32_t len) {
    if (len < HDR_LEN + 4) return;
    put_le(ev + len - 4, crc32_ieee(0, ev, len - 4), 4);
}

// ── server_uuid: generato una volta e tenuto in <data>/auto.cnf (come MySQL) ──
static char g_uuid[40];

static bool rand_bytes(uint8_t* out, size_t n) {
#ifdef _WIN32
    for (size_t i = 0; i < n; i += 4) {
        unsigned int v;
        if (rand_s(&v) != 0) return false;
        for (size_t k = 0; k < 4 && i + k < n; k++) out[i + k] = (uint8_t)(v >> (8 * k));
    }
    return true;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    size_t got = fread(out, 1, n, f);
    fclose(f);
    return got == n;
#endif
}

static void uuid_new(char* out) {
    uint8_t r[16];
    if (!rand_bytes(r, sizeof(r))) {                     // ripiego: tempo e indirizzi, basta a distinguere i server
        uint64_t x = (uint64_t)time(NULL) * 6364136223846793005ULL ^ (uint64_t)(uintptr_t)out;
        for (int i = 0; i < 16; i++) { x = x * 6364136223846793005ULL + 1442695040888963407ULL; r[i] = (uint8_t)(x >> 56); }
    }
    r[6] = (uint8_t)((r[6] & 0x0f) | 0x40);              // versione 4
    r[8] = (uint8_t)((r[8] & 0x3f) | 0x80);              // variante RFC 4122
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

static bool uuid_ok(const char* s) {
    if (strlen(s) != 36) return false;
    for (int i = 0; i < 36; i++) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F'))) return false;
    }
    return true;
}

static void uuid_load(const char* data_dir) {
    g_uuid[0] = '\0';
    if (!data_dir || !*data_dir) return;
    char p[700], line[128];
    snprintf(p, sizeof(p), "%.600s" SV_PATH_SEP "auto.cnf", data_dir);
    FILE* f = fopen(p, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "server-uuid=", 12)) continue;
            char* v = line + 12;
            v[strcspn(v, "\r\n \t")] = '\0';
            if (uuid_ok(v)) snprintf(g_uuid, sizeof(g_uuid), "%s", v);
        }
        fclose(f);
        if (g_uuid[0]) return;
    }
    uuid_new(g_uuid);
    f = fopen(p, "w");
    if (f) { fprintf(f, "[auto]\nserver-uuid=%s\n", g_uuid); fclose(f); }
}

const char* bl_server_uuid(void) {
    sv_rw_wr(&g_lock);
    if (!g_uuid[0]) uuid_new(g_uuid);                    // motore senza cartella dati: uno per processo
    sv_rw_wrunlock(&g_lock);
    return g_uuid;
}
