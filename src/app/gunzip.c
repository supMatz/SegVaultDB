// Decompressione gzip in streaming senza zlib (P4.6, import dei .sql.gz): vedi gunzip.h.
// Codici di Huffman decodificati con una tabella da 2^15 voci indicizzata dai prossimi 15 bit (ricostruita a ogni
// blocco dinamico: 64 KB di scritture ogni ~32-64 KB di testo, trascurabile). Il chiamante chiede byte in uscita;
// l'ingresso si legge a blocchi da 64 KB quando serve.
#include "gunzip.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TBITS 15
#define WSIZE 32768u
#define INBUF 65536u

enum { ST_HEADER, ST_BLOCK, ST_STORED, ST_HUFF, ST_TRAILER, ST_DONE, ST_ERROR };

struct SvGunzip {
    SvGunzipReadFn read;
    void*     ud;
    uint8_t   in[INBUF];
    size_t    in_n, in_p;
    bool      in_eof;
    long long in_total;
    uint64_t  bits;                 // bit non ancora consumati, il prossimo è il meno significativo
    int       nbits;
    int       pad;                  // bit a zero aggiunti in cima dopo la fine del file
    int       state;
    bool      last;                 // il blocco corrente è l'ultimo del membro
    uint32_t  stored_left;
    int       copy_len;             // copia in sospeso dalla finestra
    uint32_t  copy_dist;
    uint8_t   win[WSIZE];
    uint32_t  wpos;
    uint32_t  have;                 // byte in finestra (fino a WSIZE), per rifiutare distanze impossibili
    uint32_t  crc, size;
    uint16_t  lit[1u << TBITS], dist[1u << TBITS];
    char      err[96];
};

static uint32_t crc_table[256];
static void crc_init(void) {
    // (scritta da più thread con gli stessi valori: innocuo; gli import non sono concorrenti)
    if (crc_table[255]) return;                         // (l'ultima scritta)
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}

bool sv_is_gzip(const void* p, size_t n) {
    const uint8_t* b = p;
    return n >= 3 && b[0] == 0x1f && b[1] == 0x8b && b[2] == 8;
}

SvGunzip* sv_gunzip_new(SvGunzipReadFn read, void* ud) {
    crc_init();
    SvGunzip* z = calloc(1, sizeof(*z));
    if (!z) return NULL;
    z->read = read;
    z->ud = ud;
    z->state = ST_HEADER;
    return z;
}

void sv_gunzip_free(SvGunzip* z) { free(z); }
long long sv_gunzip_in_bytes(const SvGunzip* z) {
    return z->in_total - (long long)(z->in_n - z->in_p) - (long long)((z->nbits - z->pad) / 8);
}
const char* sv_gunzip_error(const SvGunzip* z) { return z->err; }

static int fail(SvGunzip* z, const char* msg) {
    if (!z->err[0]) snprintf(z->err, sizeof(z->err), "%s", msg);
    z->state = ST_ERROR;
    return -1;
}

static bool more_input(SvGunzip* z) {
    if (z->in_p < z->in_n) return true;
    if (z->in_eof) return false;
    z->in_n = z->read(z->ud, z->in, INBUF);
    z->in_p = 0;
    if (!z->in_n) { z->in_eof = true; return false; }
    z->in_total += (long long)z->in_n;
    return true;
}

// almeno n (<= 32) bit nel buffer; dopo la fine del file si aggiungono zeri (contati in pad)
static void need(SvGunzip* z, int n) {
    while (z->nbits < n) {
        uint64_t b = 0;
        if (more_input(z)) b = z->in[z->in_p++];
        else z->pad += 8;
        z->bits |= b << z->nbits;
        z->nbits += 8;
    }
}

// consuma n bit; false se fra questi c'erano bit oltre la fine del file
static bool drop(SvGunzip* z, int n) {
    z->bits >>= n;
    z->nbits -= n;
    return z->nbits >= z->pad;
}

static bool getbits(SvGunzip* z, int n, uint32_t* v) {
    if (!n) { *v = 0; return true; }
    need(z, n);
    *v = (uint32_t)(z->bits & ((1ull << n) - 1));
    return drop(z, n);
}

static void align(SvGunzip* z) { int r = (z->nbits - z->pad) & 7; drop(z, r); }

// tabella: voce = simbolo << 4 | lunghezza (0 = codice inesistente). false se il codice è sovrabbondante
static bool build(uint16_t* t, const uint8_t* len, int n) {
    int count[16] = {0}, next[16];
    for (int i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    int left = 1;
    for (int l = 1; l < 16; l++) { left = left * 2 - count[l]; if (left < 0) return false; }
    memset(t, 0, sizeof(uint16_t) << TBITS);
    int code = 0;
    for (int l = 1; l < 16; l++) { code = (code + count[l - 1]) << 1; next[l] = code; }
    for (int s = 0; s < n; s++) {
        int l = len[s];
        if (!l) continue;
        uint32_t c = (uint32_t)next[l]++, r = 0;
        for (int i = 0; i < l; i++) { r = (r << 1) | (c & 1); c >>= 1; }   // i codici entrano dal bit alto
        for (uint32_t j = r; j < (1u << TBITS); j += 1u << l) t[j] = (uint16_t)(s << 4 | l);
    }
    return true;
}

static int decode(SvGunzip* z, const uint16_t* t) {
    need(z, TBITS);
    uint16_t e = t[z->bits & ((1u << TBITS) - 1)];
    if (!(e & 15)) return -1;
    if (!drop(z, e & 15)) return -2;
    return e >> 4;
}

static bool fixed_tables(SvGunzip* z) {
    uint8_t l[288];
    int i = 0;
    for (; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;
    uint8_t d[30];
    memset(d, 5, sizeof(d));
    return build(z->lit, l, 288) && build(z->dist, d, 30);
}

static int dynamic_tables(SvGunzip* z) {
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint32_t hlit, hdist, hclen, v;
    if (!getbits(z, 5, &hlit) || !getbits(z, 5, &hdist) || !getbits(z, 4, &hclen)) return fail(z, "truncated file");
    hlit += 257; hdist += 1; hclen += 4;
    if (hlit > 286 || hdist > 30) return fail(z, "bad deflate block (too many codes)");
    uint8_t cl[19] = {0};
    for (uint32_t i = 0; i < hclen; i++) { if (!getbits(z, 3, &v)) return fail(z, "truncated file"); cl[order[i]] = (uint8_t)v; }
    if (!build(z->lit, cl, 19)) return fail(z, "bad deflate block (code lengths)");
    uint8_t len[286 + 30];
    uint32_t n = 0;
    while (n < hlit + hdist) {
        int s = decode(z, z->lit);
        if (s == -2) return fail(z, "truncated file");
        if (s < 0) return fail(z, "bad deflate block (code lengths)");
        if (s < 16) { len[n++] = (uint8_t)s; continue; }
        uint8_t rep = 0;
        uint32_t cnt;
        if (s == 16) {
            if (!n) return fail(z, "bad deflate block (repeat without a length)");
            rep = len[n - 1];
            if (!getbits(z, 2, &cnt)) return fail(z, "truncated file");
            cnt += 3;
        } else if (s == 17) { if (!getbits(z, 3, &cnt)) return fail(z, "truncated file"); cnt += 3; }
        else { if (!getbits(z, 7, &cnt)) return fail(z, "truncated file"); cnt += 11; }
        if (n + cnt > hlit + hdist) return fail(z, "bad deflate block (too many lengths)");
        while (cnt--) len[n++] = rep;
    }
    if (!len[256]) return fail(z, "bad deflate block (no end code)");
    if (!build(z->lit, len, (int)hlit) || !build(z->dist, len + hlit, (int)hdist)) return fail(z, "bad deflate block (over-subscribed code)");
    return 0;
}

static int header(SvGunzip* z) {
    uint32_t id1, id2, cm, flg, v;
    if (!getbits(z, 8, &id1) || !getbits(z, 8, &id2) || !getbits(z, 8, &cm) || !getbits(z, 8, &flg))
        return fail(z, "truncated file");
    if (id1 != 0x1f || id2 != 0x8b) return fail(z, "not a gzip file");
    if (cm != 8) return fail(z, "unknown gzip compression method");
    if (flg & 0xE0) return fail(z, "unknown gzip header flags");
    for (int i = 0; i < 6; i++) if (!getbits(z, 8, &v)) return fail(z, "truncated file");    // MTIME, XFL, OS
    if (flg & 4) {                                                                           // FEXTRA
        uint32_t lo, hi;
        if (!getbits(z, 8, &lo) || !getbits(z, 8, &hi)) return fail(z, "truncated file");
        for (uint32_t i = 0; i < (lo | hi << 8); i++) if (!getbits(z, 8, &v)) return fail(z, "truncated file");
    }
    for (int f = 8; f <= 16; f <<= 1)                                                        // FNAME, FCOMMENT
        if (flg & (uint32_t)f) do { if (!getbits(z, 8, &v)) return fail(z, "truncated file"); } while (v);
    if (flg & 2) for (int i = 0; i < 2; i++) if (!getbits(z, 8, &v)) return fail(z, "truncated file");   // FHCRC
    z->crc = 0xFFFFFFFFu;
    z->size = 0;
    z->have = 0;
    z->last = false;
    z->state = ST_BLOCK;
    return 0;
}

static const uint16_t LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  LEXT[29]  = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t  DEXT[30]  = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

long sv_gunzip_read(SvGunzip* z, void* outv, size_t cap) {
    uint8_t* out = outv;
    size_t n = 0;
    if (cap > (size_t)0x40000000) cap = 0x40000000;
    while (n < cap) {
        if (z->copy_len) {
            while (z->copy_len && n < cap) {
                uint8_t b = z->win[(z->wpos - z->copy_dist) & (WSIZE - 1)];
                out[n++] = b;
                z->win[z->wpos++ & (WSIZE - 1)] = b;
                z->copy_len--;
            }
            continue;
        }
        if (z->state == ST_HUFF) {
            int s = decode(z, z->lit);
            if (s == -2) return fail(z, "truncated file");
            if (s < 0) return fail(z, "bad deflate data (invalid code)");
            if (s < 256) { out[n++] = (uint8_t)s; z->win[z->wpos++ & (WSIZE - 1)] = (uint8_t)s; continue; }
            if (s == 256) { z->state = z->last ? ST_TRAILER : ST_BLOCK; continue; }
            s -= 257;
            if (s >= 29) return fail(z, "bad deflate data (invalid length)");
            uint32_t e, d;
            if (!getbits(z, LEXT[s], &e)) return fail(z, "truncated file");
            int len = LBASE[s] + (int)e;
            int ds = decode(z, z->dist);
            if (ds == -2) return fail(z, "truncated file");
            if (ds < 0 || ds >= 30) return fail(z, "bad deflate data (invalid distance)");
            if (!getbits(z, DEXT[ds], &d)) return fail(z, "truncated file");
            d += DBASE[ds];
            uint32_t have = z->have + (uint32_t)n;           // (have si aggiorna a fine chiamata)
            if (d > have) return fail(z, "bad deflate data (distance too far back)");
            z->copy_len = len;
            z->copy_dist = d;
            continue;
        }
        if (z->state == ST_STORED) {
            if (!z->stored_left) { z->state = z->last ? ST_TRAILER : ST_BLOCK; continue; }
            uint32_t v;
            if (!getbits(z, 8, &v)) return fail(z, "truncated file");
            out[n++] = (uint8_t)v;
            z->win[z->wpos++ & (WSIZE - 1)] = (uint8_t)v;
            z->stored_left--;
            continue;
        }
        // stati fuori dal testo: prima si chiude il conto dei byte già prodotti
        if (n) break;
        if (z->state == ST_ERROR) return -1;
        if (z->state == ST_DONE) return 0;
        if (z->state == ST_HEADER) { if (header(z) < 0) return -1; continue; }
        if (z->state == ST_BLOCK) {
            uint32_t fin, type;
            if (!getbits(z, 1, &fin) || !getbits(z, 2, &type)) return fail(z, "truncated file");
            z->last = fin;
            if (type == 0) {
                uint32_t len, nlen;
                align(z);
                if (!getbits(z, 16, &len) || !getbits(z, 16, &nlen)) return fail(z, "truncated file");
                if ((len ^ 0xFFFFu) != nlen) return fail(z, "bad deflate data (stored block length)");
                z->stored_left = len;
                z->state = ST_STORED;
            } else if (type == 1) { fixed_tables(z); z->state = ST_HUFF; }
            else if (type == 2) { if (dynamic_tables(z) < 0) return -1; z->state = ST_HUFF; }
            else return fail(z, "bad deflate data (block type 3)");
            continue;
        }
        if (z->state == ST_TRAILER) {
            uint32_t crc, size;
            align(z);
            if (!getbits(z, 32, &crc) || !getbits(z, 32, &size)) return fail(z, "truncated file");
            if ((z->crc ^ 0xFFFFFFFFu) != crc) return fail(z, "CRC error: the file is corrupt");
            if (z->size != size) return fail(z, "length error: the file is corrupt");
            // un altro membro (gzip a b > c.gz, pigz) o la fine; dopo l'ultimo, zeri o altro si ignorano come gzip -d
            bool more = z->nbits > z->pad || more_input(z);
            if (more) {
                need(z, 16);
                if ((z->bits & 0xFFFF) == 0x8b1f && z->nbits - z->pad >= 16) { z->state = ST_HEADER; continue; }
            }
            z->state = ST_DONE;
            return 0;
        }
    }
    // CRC, lunghezza e riempimento della finestra per la parte prodotta
    uint32_t c = z->crc;
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ out[i]) & 0xFF] ^ (c >> 8);
    z->crc = c;
    z->size += (uint32_t)n;
    z->have = z->have + (uint32_t)n > WSIZE ? WSIZE : z->have + (uint32_t)n;
    return (long)n;
}
