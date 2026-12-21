// ─────────────────────────────────────────────────────────────────
// FILE: src/tx/binlog_apply.c
// SCOPO: (PD1) eventi del binlog di un sorgente → SQL per la replica. Vedi binlog_apply.h.
//        Formati: QUERY, XID, ROTATE, FORMAT_DESCRIPTION, TABLE_MAP, WRITE/UPDATE/DELETE_ROWS v1 (MariaDB)
//        e v2 (MySQL 8, SegVault). I valori tornano letterali SQL: interi, DECIMAL e reali senza
//        virgolette, date e testo fra apici, byte non stampabili come X'..'.
// ─────────────────────────────────────────────────────────────────

#include "binlog_apply.h"
#include "binlog.h"
#include "../../include/sv_alloc.h"
#include "../../include/sv_strbuf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDR_LEN     19
#define ART_F       0x20               // evento artificiale (ROTATE finto all'inizio del dump): niente posizione
#define MAX_COLS    4096               // come MySQL

typedef struct {
    uint64_t tid;
    char db[SV_MAX_NAME_LEN], tbl[SV_MAX_NAME_LEN];
    int n;                 // colonne nell'evento
    int nloc;              // colonne della tabella locale (al più MAX_COLS)
    uint8_t* types;        // n
    uint16_t* meta;        // n
    BaCol* cols;           // nloc
} BaMap;

struct BinlogApply {
    BaExec exec; BaCols cols; void* ud;
    char file[256];
    uint64_t pos;
    bool crc, in_tx;
    BaMap* maps; int nmaps, capmaps;
};

static uint64_t le(const uint8_t* p, int n) { uint64_t v = 0; for (int i = n - 1; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint64_t be(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; i++) v = (v << 8) | p[i]; return v; }

// intero a lunghezza variabile del protocollo; false se esce dal buffer
static bool lenenc(const uint8_t** p, const uint8_t* end, uint64_t* out) {
    if (*p >= end) return false;
    uint8_t c = *(*p)++;
    int n = c < 251 ? 0 : c == 252 ? 2 : c == 253 ? 3 : c == 254 ? 8 : -1;
    if (n < 0 || end - *p < n) return false;
    *out = n ? le(*p, n) : c;
    *p += n;
    return true;
}

static void put_ident(SvStrBuf* b, const char* s) {
    svsb_putc(b, '`');
    for (; *s; s++) { if (*s == '`') svsb_putc(b, '`'); svsb_putc(b, *s); }
    svsb_putc(b, '`');
}

static void maps_clear(BinlogApply* a) {
    for (int i = 0; i < a->nmaps; i++) { free(a->maps[i].types); free(a->maps[i].meta); free(a->maps[i].cols); }
    a->nmaps = 0;
}

BinlogApply* ba_new(BaExec exec, BaCols cols, void* ud) {
    BinlogApply* a = sv_calloc(1, sizeof(*a));
    a->exec = exec; a->cols = cols; a->ud = ud;
    a->crc = true;                                     // la replica chiede sempre CRC32 (@master_binlog_checksum)
    a->pos = 4;
    return a;
}

void ba_free(BinlogApply* a) {
    if (!a) return;
    maps_clear(a);
    free(a->maps);
    free(a);
}

const char* ba_file(const BinlogApply* a) { return a->file; }
uint64_t ba_pos(const BinlogApply* a) { return a->pos; }
void ba_set_pos(BinlogApply* a, const char* file, uint64_t pos) { snprintf(a->file, sizeof(a->file), "%s", file ? file : ""); a->pos = pos; }
bool ba_in_tx(const BinlogApply* a) { return a->in_tx; }
void ba_reset_tx(BinlogApply* a) { a->in_tx = false; maps_clear(a); }

static bool run(BinlogApply* a, const char* sql, char* err, size_t errn) {
    char e[1024] = "";
    if (a->exec(a->ud, sql, e, sizeof(e))) return true;
    snprintf(err, errn, "%s", e[0] ? e : "error");
    return false;
}

static int table_map(BinlogApply* a, const uint8_t* p, const uint8_t* end, char* err, size_t errn);
static int rows(BinlogApply* a, uint8_t type, const uint8_t* p, const uint8_t* end, char* err, size_t errn);

// fine di transazione: COMMIT / ROLLBACK eseguiti, le mappe delle tabelle si rimandano nella prossima
static int tx_end(BinlogApply* a, const char* sql, char* err, size_t errn) {
    bool ok = run(a, sql, err, errn);
    a->in_tx = false;
    maps_clear(a);
    return ok ? 1 : -1;
}

static bool word_is(const char* s, size_t n, const char* w) {
    while (n && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ';')) n--;
    size_t wl = strlen(w);
    if (n != wl) return false;
    for (size_t i = 0; i < n; i++) if ((s[i] | 0x20) != (w[i] | 0x20)) return false;
    return true;
}

static int query(BinlogApply* a, const uint8_t* p, const uint8_t* end, char* err, size_t errn) {
    if (end - p < 13) { snprintf(err, errn, "QUERY event too short"); return -1; }
    size_t dl = p[8], svl = (size_t)le(p + 11, 2), at = 13 + svl;
    if ((size_t)(end - p) < at + dl + 1) { snprintf(err, errn, "QUERY event too short"); return -1; }
    char db[SV_MAX_NAME_LEN];
    snprintf(db, sizeof(db), "%.*s", (int)dl, (const char*)p + at);
    const char* sql = (const char*)p + at + dl + 1;
    size_t sl = (size_t)(end - (const uint8_t*)sql);
    if (word_is(sql, sl, "BEGIN") || word_is(sql, sl, "START TRANSACTION")) {
        if (!run(a, "BEGIN", err, errn)) return -1;
        a->in_tx = true;
        return 0;
    }
    if (word_is(sql, sl, "COMMIT")) return tx_end(a, "COMMIT", err, errn);
    if (word_is(sql, sl, "ROLLBACK")) return tx_end(a, "ROLLBACK", err, errn);
    size_t k = 0;
    while (k < sl && (sql[k] == ' ' || sql[k] == '\t' || sql[k] == '\n' || sql[k] == '\r')) k++;
    if (k == sl || sql[k] == '#') return a->in_tx ? 0 : 1;   // eventi finti di MariaDB ("# Dummy event …")
    char* text = sv_strndup(sql, sl);
    if (dl) {
        SvStrBuf u = {0};
        svsb_puts(&u, "USE ");
        put_ident(&u, db);
        char ue[256];
        // shortcut: un USE che fallisce (database non ancora creato) non ferma la replica: il DDL che segue
        // con nomi qualificati va lo stesso; con nomi semplici dà il suo errore
        if (u.p && !u.oom) run(a, u.p, ue, sizeof(ue));
        svsb_free(&u);
    }
    bool ok = run(a, text, err, errn);
    free(text);
    if (!ok) return -1;
    return a->in_tx ? 0 : 1;
}

int ba_event(BinlogApply* a, const uint8_t* ev, uint32_t len, char* err, size_t errn) {
    if (len < HDR_LEN || le(ev + 9, 4) != len) { snprintf(err, errn, "bad event header"); return -1; }
    uint8_t type = ev[4];
    uint32_t log_pos = (uint32_t)le(ev + 13, 4);
    uint16_t flags = (uint16_t)le(ev + 17, 2);
    if (type == 15) a->crc = bl_event_crc_ok(ev, len);  // FORMAT_DESCRIPTION: col CRC in coda o no
    uint32_t blen = len - HDR_LEN;
    if (a->crc) {
        if (blen < 4 || !bl_event_crc_ok(ev, len)) { snprintf(err, errn, "checksum mismatch in event type %u", type); return -1; }
        blen -= 4;
    }
    const uint8_t* p = ev + HDR_LEN;
    const uint8_t* end = p + blen;
    if (type == 4) {                                   // ROTATE: posizione(8) + nome del file
        if (blen < 8) { snprintf(err, errn, "ROTATE event too short"); return -1; }
        size_t nl = blen - 8;
        if (nl >= sizeof(a->file)) nl = sizeof(a->file) - 1;
        memcpy(a->file, p + 8, nl);
        a->file[nl] = '\0';
        a->pos = le(p, 8);
        maps_clear(a);
        return a->in_tx ? 0 : 1;
    }
    if (type != 27 && type != 41 && log_pos && !(flags & ART_F)) a->pos = log_pos;
    switch (type) {
    case 15:                                           // un nuovo FORMAT_DESCRIPTION: il sorgente è ripartito
        maps_clear(a);
        if (a->in_tx) { a->in_tx = false; if (!run(a, "ROLLBACK", err, errn)) return -1; }
        return 0;
    case 2:  return query(a, p, end, err, errn);
    case 16: return tx_end(a, "COMMIT", err, errn);   // XID
    case 19: return table_map(a, p, end, err, errn);
    case 23: case 24: case 25: case 30: case 31: case 32: return rows(a, type, p, end, err, errn);
    case 3: case 14: case 27: case 28: case 29: case 33: case 34: case 35: case 41:
    case 160: case 161: case 162: case 163:
        return 0;                                      // stop, user var, heartbeat, ignorabile, testo delle righe, GTID
    case 5: case 13:
        snprintf(err, errn, "event type %u: the source must use binlog_format=ROW", type);
        return -1;
    default:
        snprintf(err, errn, "event type %u is not supported", type);
        return -1;
    }
}

// byte di metadati che TABLE_MAP porta per ogni tipo di colonna
static int meta_len(uint8_t t) {
    switch (t) {
    case 4: case 5: case 17: case 18: case 19: case 245: case 249: case 250: case 251: case 252: case 255: return 1;
    case 15: case 16: case 246: case 247: case 248: case 253: case 254: return 2;
    default: return 0;
    }
}

// TABLE_MAP: id della tabella → nome, tipi e metadati delle colonne nell'evento, colonne locali
static int table_map(BinlogApply* a, const uint8_t* p, const uint8_t* end, char* err, size_t errn) {
    if (end - p < 9) goto short_ev;
    uint64_t tid = le(p, 6);
    p += 8;                                            // id(6) + flag(2)
    size_t dl = *p++;
    if ((size_t)(end - p) < dl + 2) goto short_ev;
    char db[SV_MAX_NAME_LEN], tbl[SV_MAX_NAME_LEN];
    snprintf(db, sizeof(db), "%.*s", (int)dl, (const char*)p);
    p += dl + 1;
    size_t tl = *p++;
    if ((size_t)(end - p) < tl + 1) goto short_ev;
    snprintf(tbl, sizeof(tbl), "%.*s", (int)tl, (const char*)p);
    p += tl + 1;
    uint64_t n, ml;
    if (!lenenc(&p, end, &n) || n == 0 || n > MAX_COLS || (uint64_t)(end - p) < n) goto short_ev;
    const uint8_t* types = p;
    p += n;
    if (!lenenc(&p, end, &ml) || (uint64_t)(end - p) < ml) goto short_ev;
    const uint8_t* mp = p, *mend = p + ml;
    BaMap m = { .tid = tid, .n = (int)n };
    snprintf(m.db, sizeof(m.db), "%s", db);
    snprintf(m.tbl, sizeof(m.tbl), "%s", tbl);
    m.types = sv_malloc(n);
    memcpy(m.types, types, n);
    m.meta = sv_calloc(n, sizeof(uint16_t));
    for (uint64_t i = 0; i < n; i++) {
        int k = meta_len(types[i]);
        if (mend - mp < k) { free(m.types); free(m.meta); goto short_ev; }
        m.meta[i] = (uint16_t)(k == 0 ? 0 : k == 1 ? mp[0] : mp[0] | mp[1] << 8);
        mp += k;
    }
    m.cols = sv_calloc(n, sizeof(BaCol));
    m.nloc = a->cols(a->ud, db, tbl, m.cols, (int)n);
    if (m.nloc < 0) {
        free(m.types); free(m.meta); free(m.cols);
        snprintf(err, errn, "unknown table %s.%s", db, tbl);
        return -1;
    }
    for (int i = 0; i < a->nmaps; i++)
        if (a->maps[i].tid == tid) {
            free(a->maps[i].types); free(a->maps[i].meta); free(a->maps[i].cols);
            a->maps[i] = m;
            return 0;
        }
    if (a->nmaps == a->capmaps) {
        a->capmaps = a->capmaps ? a->capmaps * 2 : 8;
        a->maps = sv_realloc(a->maps, (size_t)a->capmaps * sizeof(BaMap));
    }
    a->maps[a->nmaps++] = m;
    return 0;
short_ev:
    snprintf(err, errn, "TABLE_MAP event too short");
    return -1;
}

static void civil_from_days(int64_t z, int* y, unsigned* m, unsigned* d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

// ".ffffff" tagliato a fsp cifre
static void put_us(SvStrBuf* b, unsigned us, int fsp) {
    if (fsp <= 0) return;
    char t[16];
    snprintf(t, sizeof(t), "%06u", us % 1000000);
    svsb_putc(b, '.');
    svsb_put(b, t, (size_t)(fsp > 6 ? 6 : fsp));
}

// microsecondi da (fsp+1)/2 byte big-endian
static unsigned frac_us(const uint8_t* p, int fsp) {
    int k = (fsp + 1) / 2;
    return k == 3 ? (unsigned)be(p, 3) : k == 2 ? (unsigned)be(p, 2) * 100 : k == 1 ? (unsigned)p[0] * 10000 : 0;
}

static const int dig2bytes[10] = { 0, 1, 1, 2, 2, 3, 3, 4, 4, 4 };

// DECIMAL binario di MySQL (precisione, scala) → testo
static bool put_decimal(SvStrBuf* b, const uint8_t* src, int prec, int scale) {
    int intg = prec - scale, i0 = intg / 9, i0x = intg % 9, f0 = scale / 9, f0x = scale % 9;
    int sz = dig2bytes[i0x] + i0 * 4 + f0 * 4 + dig2bytes[f0x];
    uint8_t d[64];
    if (sz <= 0 || sz > (int)sizeof(d)) return false;
    memcpy(d, src, (size_t)sz);
    bool neg = !(d[0] & 0x80);
    d[0] ^= 0x80;
    if (neg) for (int i = 0; i < sz; i++) d[i] ^= 0xff;
    char ip[96]; int il = 0;
    const uint8_t* p = d;
    if (i0x) { il += snprintf(ip + il, sizeof(ip) - (size_t)il, "%u", (unsigned)be(p, dig2bytes[i0x])); p += dig2bytes[i0x]; }
    for (int i = 0; i < i0; i++, p += 4) il += snprintf(ip + il, sizeof(ip) - (size_t)il, "%09u", (unsigned)be(p, 4));
    const char* s = ip;
    while (*s == '0' && s[1]) s++;
    if (neg) svsb_putc(b, '-');
    svsb_puts(b, il ? s : "0");
    if (!scale) return true;
    svsb_putc(b, '.');
    for (int i = 0; i < f0; i++, p += 4) svsb_printf(b, "%09u", (unsigned)be(p, 4));
    if (f0x) svsb_printf(b, "%0*u", f0x, (unsigned)be(p, dig2bytes[f0x]));
    return true;
}

// byte → letterale SQL: fra apici se stampabile, altrimenti X'..'
static void put_bytes(SvStrBuf* b, const uint8_t* s, size_t n) {
    bool plain = true;
    for (size_t i = 0; i < n && plain; i++) plain = s[i] >= 0x20 && s[i] != '\'' && s[i] != '\\' && s[i] != 0xC0;
    if (plain) { svsb_putc(b, '\''); svsb_put(b, s, n); svsb_putc(b, '\''); return; }
    static const char hx[] = "0123456789ABCDEF";
    svsb_puts(b, "X'");
    for (size_t i = 0; i < n; i++) { svsb_putc(b, hx[s[i] >> 4]); svsb_putc(b, hx[s[i] & 15]); }
    svsb_putc(b, '\'');
}

// un valore della riga → letterale SQL in b; avanza *pp. false = tipo non gestito o evento corto (err)
static bool put_value(SvStrBuf* b, uint8_t t, uint16_t meta, bool uns, const uint8_t** pp, const uint8_t* end, char* err, size_t errn) {
    const uint8_t* p = *pp;
    size_t left = (size_t)(end - p), need = 0;
    uint8_t m0 = meta & 0xff, m1 = meta >> 8;
    if (t == 254 && (m0 & 0x30) != 0x30) { t = m0 | 0x30; meta = (uint16_t)((((m0 & 0x30) ^ 0x30) << 4) | m1); }
    else if (t == 254) { t = m0; meta = m1; }
    switch (t) {
    case 1: case 13: need = 1; break;
    case 2: need = 2; break;
    case 9: case 10: need = 3; break;
    case 3: case 4: need = 4; break;
    case 5: case 8: need = 8; break;
    case 17: need = 4 + (size_t)(m0 + 1) / 2; break;
    case 18: need = 5 + (size_t)(m0 + 1) / 2; break;
    case 19: need = 3 + (size_t)(m0 + 1) / 2; break;
    case 246: {
        int prec = m0, scale = m1, intg = prec - scale;
        if (prec < 1 || prec > 65 || scale > 30 || scale > prec) { snprintf(err, errn, "bad DECIMAL(%d,%d) in TABLE_MAP", prec, scale); return false; }
        need = (size_t)(dig2bytes[intg % 9] + intg / 9 * 4 + scale / 9 * 4 + dig2bytes[scale % 9]);
        break;
    }
    case 15: case 253: case 254: {
        size_t pl = meta < 256 ? 1 : 2;
        if (left < pl) goto short_row;
        need = pl + (size_t)le(p, (int)pl);
        break;
    }
    case 249: case 250: case 251: case 252: {
        if (m0 < 1 || m0 > 4) { snprintf(err, errn, "bad BLOB length size %u in TABLE_MAP", m0); return false; }
        if (left < m0) goto short_row;
        need = m0 + (size_t)le(p, m0);
        break;
    }
    default:
        // shortcut: ENUM, SET, BIT, JSON, GEOMETRY e i tipi data/ora di prima di MySQL 5.6 fermano la replica;
        // ENUM e SET vorrebbero l'elenco dei valori del sorgente (binlog_row_metadata=FULL), JSON il suo formato binario
        snprintf(err, errn, "column type %u is not supported by the replica", t);
        return false;
    }
    if (left < need) goto short_row;
    *pp = p + need;
    char t1[64];
    switch (t) {
    case 1:  svsb_printf(b, "%d", uns ? (int)p[0] : (int)(int8_t)p[0]); return true;
    case 2:  svsb_printf(b, "%d", uns ? (int)le(p, 2) : (int)(int16_t)le(p, 2)); return true;
    case 9:  { int v = (int)le(p, 3); if (!uns && (v & 0x800000)) v -= 0x1000000; svsb_printf(b, "%d", v); return true; }
    case 3:  svsb_printf(b, "%lld", uns ? (long long)le(p, 4) : (long long)(int32_t)le(p, 4)); return true;
    case 8:  if (uns) svsb_printf(b, "%llu", (unsigned long long)le(p, 8)); else svsb_printf(b, "%lld", (long long)(int64_t)le(p, 8)); return true;
    case 13: svsb_printf(b, "%d", p[0] ? 1900 + p[0] : 0); return true;
    case 4:  { uint32_t u = (uint32_t)le(p, 4); float f; memcpy(&f, &u, 4); svsb_printf(b, "%.9g", (double)f); return true; }
    case 5:  { uint64_t u = le(p, 8); double f; memcpy(&f, &u, 8); svsb_printf(b, "%.17g", f); return true; }
    case 10: { unsigned v = (unsigned)le(p, 3); svsb_printf(b, "'%04u-%02u-%02u'", v >> 9, (v >> 5) & 15, v & 31); return true; }
    case 18: {
        uint64_t v = be(p, 5) - 0x8000000000ull, ymd = v >> 17, ym = ymd >> 5, hms = v & 0x1ffff;
        snprintf(t1, sizeof(t1), "'%04u-%02u-%02u %02u:%02u:%02u", (unsigned)(ym / 13), (unsigned)(ym % 13), (unsigned)(ymd & 31),
                 (unsigned)(hms >> 12), (unsigned)((hms >> 6) & 63), (unsigned)(hms & 63));
        svsb_puts(b, t1);
        put_us(b, frac_us(p + 5, m0), m0);
        svsb_putc(b, '\'');
        return true;
    }
    case 17: {
        uint64_t s = be(p, 4);
        if (!s) { svsb_puts(b, "'0000-00-00 00:00:00'"); return true; }
        int y; unsigned mo, d;
        civil_from_days((int64_t)(s / 86400), &y, &mo, &d);
        unsigned r = (unsigned)(s % 86400);
        svsb_printf(b, "'%04d-%02u-%02u %02u:%02u:%02u", y, mo, d, r / 3600, r / 60 % 60, r % 60);
        put_us(b, frac_us(p + 4, m0), m0);
        svsb_putc(b, '\'');
        return true;
    }
    case 19: {
        int k = 3 + (m0 + 1) / 2;
        int64_t v = (int64_t)be(p, k) - (int64_t)(0x800000ll << (8 * (k - 3)));
        bool neg = v < 0;
        if (neg) v = -v;
        int sh = 8 * (k - 3);
        uint64_t ip = (uint64_t)v >> sh, fr = (uint64_t)v & ((1ull << sh) - 1);
        unsigned us = (unsigned)(k == 6 ? fr : k == 5 ? fr * 100 : fr * 10000);
        svsb_printf(b, "'%s%02u:%02u:%02u", neg ? "-" : "", (unsigned)(ip >> 12), (unsigned)((ip >> 6) & 63), (unsigned)(ip & 63));
        put_us(b, us, m0);
        svsb_putc(b, '\'');
        return true;
    }
    case 246: return put_decimal(b, p, m0, m1);
    case 15: case 253: case 254: { size_t pl = meta < 256 ? 1 : 2; put_bytes(b, p + pl, need - pl); return true; }
    default: put_bytes(b, p + m0, need - m0); return true;    // BLOB e TEXT
    }
short_row:
    snprintf(err, errn, "ROWS event too short");
    return false;
}

static bool bit(const uint8_t* bm, int i) { return (bm[i >> 3] >> (i & 7)) & 1; }

// un'immagine di riga: in v i letterali delle colonne presenti, ognuno chiuso da '\0';
// off[i] è dove comincia quello della colonna i, SIZE_MAX se il sorgente non l'ha mandata
static bool row_image(const BaMap* m, const uint8_t* present, const uint8_t** pp, const uint8_t* end,
                      SvStrBuf* v, size_t* off, char* err, size_t errn) {
    const uint8_t* p = *pp;
    int np = 0;
    for (int i = 0; i < m->n; i++) np += bit(present, i);
    size_t nb = ((size_t)np + 7) / 8;
    if ((size_t)(end - p) < nb) { snprintf(err, errn, "ROWS event too short"); return false; }
    const uint8_t* nulls = p;
    p += nb;
    v->n = 0;
    for (int i = 0, j = 0; i < m->n; i++) {
        off[i] = SIZE_MAX;
        if (!bit(present, i)) continue;
        off[i] = v->n;
        if (bit(nulls, j++)) svsb_puts(v, "NULL");
        else if (!put_value(v, m->types[i], m->meta[i], i < m->nloc && m->cols[i].uns, &p, end, err, errn)) return false;
        svsb_putc(v, '\0');
    }
    *pp = p;
    return true;
}

static void put_table(SvStrBuf* b, const BaMap* m) { put_ident(b, m->db); svsb_putc(b, '.'); put_ident(b, m->tbl); }

// WRITE → REPLACE INTO: rifare l'evento dopo un crollo fra il COMMIT e la posizione salvata non duplica.
// UPDATE e DELETE trovano la riga con la chiave primaria, o con tutte le colonne se il sorgente non la manda.
// shortcut: TIMESTAMP arriva in UTC e il testo si suppone UTF-8; una replica con un altro fuso o charset va convertita qui
static int rows(BinlogApply* a, uint8_t type, const uint8_t* p, const uint8_t* end, char* err, size_t errn) {
    if (end - p < 8) goto short_ev;
    uint64_t tid = le(p, 6);
    unsigned flags = (unsigned)le(p + 6, 2);
    p += 8;
    if (tid == 0xffffffffffffull) return (flags & 1) && !a->in_tx ? 1 : 0;   // evento finto di fine istruzione
    if (type >= 30) {                                   // v2: extra_data, la lunghezza conta anche sé stessa
        if (end - p < 2) goto short_ev;
        size_t xl = (size_t)le(p, 2);
        if (xl < 2 || (size_t)(end - p) < xl) goto short_ev;
        p += xl;
    }
    uint64_t n;
    if (!lenenc(&p, end, &n)) goto short_ev;
    BaMap* m = NULL;
    for (int i = 0; i < a->nmaps && !m; i++) if (a->maps[i].tid == tid) m = &a->maps[i];
    if (!m) { snprintf(err, errn, "ROWS event for an unknown table id %llu", (unsigned long long)tid); return -1; }
    if (n != (uint64_t)m->n) {
        snprintf(err, errn, "ROWS event for %s.%s has %llu columns, its TABLE_MAP %d", m->db, m->tbl, (unsigned long long)n, m->n);
        return -1;
    }
    bool upd = type == 24 || type == 31, ins = type == 23 || type == 30;
    size_t bl = ((size_t)m->n + 7) / 8;
    if ((size_t)(end - p) < bl * (upd ? 2 : 1)) goto short_ev;
    const uint8_t* pres = p, * pres2 = upd ? p + bl : p;
    p += bl * (upd ? 2 : 1);
    int nu = m->n < m->nloc ? m->n : m->nloc;
    bool pk = false;                                    // chiave primaria intera nell'immagine "prima"
    for (int i = 0; i < m->nloc; i++)
        if (m->cols[i].pk) { pk = i < nu && bit(pres, i); if (!pk) break; }
    SvStrBuf sql = {0}, v1 = {0}, v2 = {0};
    size_t* off1 = sv_malloc(sizeof(size_t) * 2 * (size_t)m->n), * off2 = off1 + m->n;
    int rc = -1;
    while (p < end) {
        if (!row_image(m, pres, &p, end, &v1, off1, err, errn)) goto out;
        if (upd && !row_image(m, pres2, &p, end, &v2, off2, err, errn)) goto out;
        if (v1.oom || v2.oom) { snprintf(err, errn, "out of memory"); goto out; }
        const size_t* val = upd ? off2 : off1;          // valori da scrivere
        const char* vs = upd ? v2.p : v1.p;
        int nset = 0, nkey = 0;
        sql.n = 0;
        svsb_puts(&sql, ins ? "REPLACE INTO " : upd ? "UPDATE " : "DELETE FROM ");
        put_table(&sql, m);
        for (int i = 0; upd && i < nu; i++) if (!m->cols[i].skip && val[i] != SIZE_MAX) {
            svsb_puts(&sql, nset++ ? ", " : " SET ");
            put_ident(&sql, m->cols[i].name); svsb_puts(&sql, " = "); svsb_puts(&sql, vs + val[i]);
        }
        if (ins) {
            for (int i = 0; i < nu; i++) if (!m->cols[i].skip && val[i] != SIZE_MAX) { svsb_puts(&sql, nset++ ? ", " : " ("); put_ident(&sql, m->cols[i].name); }
            svsb_puts(&sql, ") VALUES");
            for (int i = 0, k = 0; i < nu; i++) if (!m->cols[i].skip && val[i] != SIZE_MAX) { svsb_puts(&sql, k++ ? ", " : " ("); svsb_puts(&sql, vs + val[i]); }
            svsb_putc(&sql, ')');
        } else {
            // senza chiave primaria: tutte le colonne salvo generate, nascoste e reali (FLOAT e DOUBLE si confrontano male)
            for (int i = 0; i < nu; i++) {
                if (off1[i] == SIZE_MAX || (pk ? !m->cols[i].pk : (m->cols[i].skip || m->types[i] == 4 || m->types[i] == 5))) continue;
                svsb_puts(&sql, nkey++ ? " AND " : " WHERE ");
                put_ident(&sql, m->cols[i].name); svsb_puts(&sql, pk ? " = " : " <=> "); svsb_puts(&sql, v1.p + off1[i]);
            }
            if (!nkey) { snprintf(err, errn, "cannot identify the row in %s.%s", m->db, m->tbl); goto out; }
            svsb_puts(&sql, " LIMIT 1");
        }
        if ((ins || upd) && !nset) continue;            // nessuna colonna da scrivere
        if (sql.oom) { snprintf(err, errn, "out of memory"); goto out; }
        if (!run(a, sql.p, err, errn)) goto out;
    }
    rc = (flags & 1) && !a->in_tx ? 1 : 0;
out:
    free(off1);
    svsb_free(&sql); svsb_free(&v1); svsb_free(&v2);
    return rc;
short_ev:
    snprintf(err, errn, "ROWS event too short");
    return -1;
}
