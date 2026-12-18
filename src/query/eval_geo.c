/*
SCOPO: funzioni spaziali di MySQL (P4.2 passo a). Un valore GEOMETRY è nel formato interno di MySQL: 4 byte di SRID
       (little endian) + WKB, così HEX(), il protocollo e i dump danno gli stessi byte di MySQL. Si conserva come BLOB
       (byte veri codificati con binesc.h). WKT in entrata e in uscita, GeoJSON in uscita, coordinate, distanze
       (cartesiana, sulla sfera, geodetica WGS84 per SRID 4326), MBR*, ST_Contains/ST_Within, area e lunghezza.
       Con SRID 4326 il WKT è in ordine latitudine longitudine (come MySQL 8); dentro x = longitudine, y = latitudine.
*/
#include "exec_int.h"
#include <math.h>

#define GEO_MAXDEPTH 32

// ── byte grezzi ──

typedef struct { uint8_t* p; size_t n, cap; bool oom; } WB;

static void wb_put(WB* w, const void* s, size_t n) {
    if (w->oom) return;
    if (w->n + n > w->cap) {
        size_t nc = w->cap ? w->cap * 2 : 64;
        while (nc < w->n + n) nc *= 2;
        uint8_t* q = realloc(w->p, nc);
        if (!q) { w->oom = true; return; }
        w->p = q; w->cap = nc;
    }
    memcpy(w->p + w->n, s, n);
    w->n += n;
}
static void wb_u8(WB* w, uint8_t v) { wb_put(w, &v, 1); }
static void wb_u32(WB* w, uint32_t v) { uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; wb_put(w, b, 4); }
static void wb_dbl(WB* w, double d) { uint64_t u; memcpy(&u, &d, 8); for (int i = 0; i < 8; i++) wb_u8(w, (uint8_t)(u >> (8 * i))); }
static void wb_patch32(WB* w, size_t at, uint32_t v) { if (!w->oom) for (int i = 0; i < 4; i++) w->p[at + i] = (uint8_t)(v >> (8 * i)); }

// risultato: byte veri -> valore BLOB (codifica binesc)
static void geo_result(EvalCtx* c, EvalVal* out, const uint8_t* p, size_t n) {
    TextBuf tb = {0};
    for (size_t i = 0; i < n; i++) { char e2[2] = {0}; tb_put(&tb, e2, sv_bin_put(p[i], e2)); }
    tb_result(c, out, &tb);
}

static void geo_errname(char* lo, size_t n, const char* f) {
    size_t i = 0;
    for (; f[i] && i + 1 < n; i++) lo[i] = (char)tolower((unsigned char)f[i]);
    lo[i] = '\0';
}

static void geo_invalid(EvalCtx* c, const char* f) {
    char lo[64];
    geo_errname(lo, sizeof(lo), f);
    ctx_error(c, "Invalid GIS data provided to function %s.", lo);
}

// ── WKT -> WKB ──

typedef struct { const char* s; bool swap; bool geo; bool bad; } WP;

static void wp_ws(WP* p) { while (isspace((unsigned char)*p->s)) p->s++; }
static bool wp_ch(WP* p, char ch) { wp_ws(p); if (*p->s == ch) { p->s++; return true; } return false; }
static bool wp_word(WP* p, const char* w) {
    wp_ws(p);
    size_t l = strlen(w);
    if (strncasecmp(p->s, w, l) || isalnum((unsigned char)p->s[l]) || p->s[l] == '_') return false;
    p->s += l;
    return true;
}

static bool wp_num(WP* p, double* v) {
    wp_ws(p);
    char* e;
    *v = strtod(p->s, &e);
    if (e == p->s || !isfinite(*v)) return false;
    p->s = e;
    return true;
}

// un punto "x y": con SRID geografico il testo è lat lon
static bool wp_point(WP* p, WB* w, double* fx, double* fy) {
    double a, b;
    if (!wp_num(p, &a) || !wp_num(p, &b)) return false;
    double x = p->swap ? b : a, y = p->swap ? a : b;
    wb_dbl(w, x); wb_dbl(w, y);
    if (fx) { *fx = x; *fy = y; }
    return true;
}

// "( x y, x y, ... )": quanti punti; min = minimo, closed = primo == ultimo
static bool wp_list(WP* p, WB* w, int min, bool closed) {
    if (!wp_ch(p, '(')) return false;
    size_t at = w->n;
    wb_u32(w, 0);
    uint32_t k = 0;
    double x0 = 0, y0 = 0, x = 0, y = 0;
    do {
        if (!wp_point(p, w, &x, &y)) return false;
        if (!k) { x0 = x; y0 = y; }
        k++;
    } while (wp_ch(p, ','));
    if (!wp_ch(p, ')') || (int)k < min || (closed && (x != x0 || y != y0))) return false;
    wb_patch32(w, at, k);
    return true;
}

static bool wp_polybody(WP* p, WB* w) {
    if (!wp_ch(p, '(')) return false;
    size_t at = w->n;
    wb_u32(w, 0);
    uint32_t k = 0;
    do { if (!wp_list(p, w, 4, true)) return false; k++; } while (wp_ch(p, ','));
    if (!wp_ch(p, ')')) return false;
    wb_patch32(w, at, k);
    return true;
}

static void wb_head(WB* w, uint32_t type) { wb_u8(w, 1); wb_u32(w, type); }

// una geometria con il suo nome; restituisce il tipo WKB (1..7) o 0
static uint32_t wp_geom(WP* p, WB* w, int depth) {
    if (depth > GEO_MAXDEPTH) return 0;
    if (wp_word(p, "POINT")) {
        wb_head(w, 1);
        return wp_ch(p, '(') && wp_point(p, w, NULL, NULL) && wp_ch(p, ')') ? 1 : 0;
    }
    if (wp_word(p, "LINESTRING")) { wb_head(w, 2); return wp_list(p, w, 2, false) ? 2 : 0; }
    if (wp_word(p, "POLYGON")) { wb_head(w, 3); return wp_polybody(p, w) ? 3 : 0; }
    uint32_t t = wp_word(p, "MULTIPOINT") ? 4 : wp_word(p, "MULTILINESTRING") ? 5 : wp_word(p, "MULTIPOLYGON") ? 6 :
                 (wp_word(p, "GEOMETRYCOLLECTION") || wp_word(p, "GEOMCOLLECTION")) ? 7 : 0;
    if (!t) return 0;
    wb_head(w, t);
    size_t at = w->n;
    wb_u32(w, 0);
    if (t == 7 && wp_word(p, "EMPTY")) return 7;
    if (!wp_ch(p, '(')) return 0;
    uint32_t k = 0;
    if (t == 7 && wp_ch(p, ')')) return 7;             // GEOMETRYCOLLECTION()
    do {
        if (t == 4) {                                   // MULTIPOINT(1 1, 2 2) o ((1 1), (2 2))
            bool par = wp_ch(p, '(');
            wb_head(w, 1);
            if (!wp_point(p, w, NULL, NULL) || (par && !wp_ch(p, ')'))) return 0;
        } else if (t == 5) { wb_head(w, 2); if (!wp_list(p, w, 2, false)) return 0; }
        else if (t == 6) { wb_head(w, 3); if (!wp_polybody(p, w)) return 0; }
        else if (!wp_geom(p, w, depth + 1)) return 0;
        k++;
    } while (wp_ch(p, ','));
    if (!wp_ch(p, ')')) return 0;
    wb_patch32(w, at, k);
    return t;
}

// ── lettura del WKB ──

typedef struct { const uint8_t* p; size_t n, i; bool le; bool bad; } GR;

static uint32_t gr_u32(GR* r) {
    if (r->i + 4 > r->n) { r->bad = true; return 0; }
    const uint8_t* b = r->p + r->i;
    r->i += 4;
    return r->le ? (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24
                 : (uint32_t)b[3] | (uint32_t)b[2] << 8 | (uint32_t)b[1] << 16 | (uint32_t)b[0] << 24;
}
static double gr_dbl(GR* r) {
    if (r->i + 8 > r->n) { r->bad = true; return 0; }
    uint64_t u = 0;
    for (int k = 0; k < 8; k++) u |= (uint64_t)r->p[r->i + (r->le ? k : 7 - k)] << (8 * k);
    r->i += 8;
    double d;
    memcpy(&d, &u, 8);
    if (!isfinite(d)) r->bad = true;
    return d;
}
static uint32_t gr_head(GR* r) {
    if (r->i >= r->n) { r->bad = true; return 0; }
    uint8_t bo = r->p[r->i++];
    if (bo > 1) { r->bad = true; return 0; }
    r->le = bo == 1;
    uint32_t t = gr_u32(r);
    if (t < 1 || t > 7) r->bad = true;
    return t;
}
// un conteggio plausibile per i byte che restano (ogni elemento ne occupa almeno `each`)
static uint32_t gr_count(GR* r, size_t each) {
    uint32_t k = gr_u32(r);
    if (!r->bad && (size_t)k > (r->n - r->i) / each) r->bad = true;
    return r->bad ? 0 : k;
}

// ── modello piatto: parti (punto, linea, poligono), anelli, punti ──

typedef struct { int kind, r0, nr; } GPart;          // kind 1 punto, 2 linea, 3 poligono
typedef struct { int p0, np; } GRing;
typedef struct {
    uint32_t srid, type;
    double* xy; int np, cp;
    GRing* rg; int nr, cr;
    GPart* pa; int npa, cpa;
    bool oom;
} Geo;

static void* geo_grow(void* p, int* cap, int need, size_t sz, bool* oom) {
    if (need <= *cap) return p;
    int nc = *cap ? *cap * 2 : 8;
    while (nc < need) nc *= 2;
    void* q = realloc(p, (size_t)nc * sz);
    if (!q) { *oom = true; return p; }
    *cap = nc;
    return q;
}

static void geo_free(Geo* g) { free(g->xy); free(g->rg); free(g->pa); memset(g, 0, sizeof(*g)); }

static void geo_ring(GR* r, Geo* g, uint32_t n, int min, bool closed) {
    if ((int)n < min) { r->bad = true; return; }
    g->xy = geo_grow(g->xy, &g->cp, g->np + (int)n, 2 * sizeof(double), &g->oom);
    g->rg = geo_grow(g->rg, &g->cr, g->nr + 1, sizeof(GRing), &g->oom);
    if (g->oom) { r->bad = true; return; }
    g->rg[g->nr].p0 = g->np;
    g->rg[g->nr].np = (int)n;
    g->nr++;
    for (uint32_t k = 0; k < n && !r->bad; k++) { g->xy[2 * g->np] = gr_dbl(r); g->xy[2 * g->np + 1] = gr_dbl(r); g->np++; }
    if (closed && !r->bad) {
        double* a = &g->xy[2 * (g->np - (int)n)], * b = &g->xy[2 * (g->np - 1)];
        if (a[0] != b[0] || a[1] != b[1]) r->bad = true;
    }
}

static void geo_part(Geo* g, int kind, int r0) {
    g->pa = geo_grow(g->pa, &g->cpa, g->npa + 1, sizeof(GPart), &g->oom);
    if (g->oom) return;
    g->pa[g->npa].kind = kind; g->pa[g->npa].r0 = r0; g->pa[g->npa].nr = g->nr - r0;
    g->npa++;
}

// want = tipo atteso dentro una MULTI* (0 = qualsiasi)
static uint32_t geo_read(GR* r, Geo* g, int depth, uint32_t want) {
    if (depth > GEO_MAXDEPTH) { r->bad = true; return 0; }
    uint32_t t = gr_head(r);
    if (r->bad || (want && t != want)) { r->bad = true; return 0; }
    int r0 = g->nr;
    if (t == 1) { geo_ring(r, g, 1, 1, false); geo_part(g, 1, r0); }
    else if (t == 2) { geo_ring(r, g, gr_count(r, 16), 2, false); geo_part(g, 2, r0); }
    else if (t == 3) {
        uint32_t k = gr_count(r, 4);
        if (!k) r->bad = true;
        for (uint32_t i = 0; i < k && !r->bad; i++) geo_ring(r, g, gr_count(r, 16), 4, true);
        geo_part(g, 3, r0);
    } else {
        uint32_t k = gr_count(r, 5);
        if (!k && t != 7) r->bad = true;
        for (uint32_t i = 0; i < k && !r->bad; i++) geo_read(r, g, depth + 1, t == 7 ? 0 : t - 3);
    }
    if (g->oom) r->bad = true;
    return t;
}

// il valore di un argomento: SRID + WKB in un Geo; false (con l'errore di MySQL) se non è una geometria
static bool geo_get(EvalCtx* c, const char* f, EvalVal* v, Geo* g, uint8_t** raw, size_t* rawn) {
    memset(g, 0, sizeof(*g));
    const char* s = ev_s(v);
    size_t l = strlen(s);
    uint8_t* b = sv_malloc(l + 1);
    if (!b) { ctx_error(c, "%s", "Out of memory"); return false; }
    size_t n = sv_bin_decode(s, l, (char*)b);
    GR r = { b, n, 4, true, false };
    if (n >= 9) {
        g->srid = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
        g->type = geo_read(&r, g, 0, 0);
    }
    if (n < 9 || r.bad || r.i != n) { free(b); geo_free(g); geo_invalid(c, f); return false; }
    if (raw) { *raw = b; *rawn = n; } else free(b);
    return true;
}

static bool geo_geographic(uint32_t srid) { return srid == 4326; }

// ── uscita: WKT e GeoJSON ──

// il numero più corto che si rilegge uguale (come MySQL: 1.5, 2, 0.1)
static void geo_numtxt(char* b, size_t n, double d) {
    if (d == 0) d = 0;                                  // niente -0
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(b, n, "%.*g", prec, d);
        bool expo = strchr(b, 'e') != NULL && fabs(d) >= 1e-5 && fabs(d) < 1e15;
        if (!expo && strtod(b, NULL) == d) return;
    }
}

static void geo_pt_txt(TextBuf* tb, double x, double y, bool swap, const char* sep) {
    char a[40], b[40];
    geo_numtxt(a, sizeof(a), swap ? y : x);
    geo_numtxt(b, sizeof(b), swap ? x : y);
    tb_put(tb, a, strlen(a)); tb_put(tb, sep, strlen(sep)); tb_put(tb, b, strlen(b));
}

static void wkt_list(GR* r, TextBuf* tb, bool swap) {
    uint32_t k = gr_count(r, 16);
    tb_put(tb, "(", 1);
    for (uint32_t i = 0; i < k && !r->bad; i++) {
        double x = gr_dbl(r), y = gr_dbl(r);
        if (i) tb_put(tb, ",", 1);
        geo_pt_txt(tb, x, y, swap, " ");
    }
    tb_put(tb, ")", 1);
}

static void wkt_poly(GR* r, TextBuf* tb, bool swap) {
    uint32_t k = gr_count(r, 4);
    tb_put(tb, "(", 1);
    for (uint32_t i = 0; i < k && !r->bad; i++) { if (i) tb_put(tb, ",", 1); wkt_list(r, tb, swap); }
    tb_put(tb, ")", 1);
}

static const char* const GEO_NAMES[8] = { "", "POINT", "LINESTRING", "POLYGON", "MULTIPOINT", "MULTILINESTRING",
                                          "MULTIPOLYGON", "GEOMETRYCOLLECTION" };

// tag = con il nome del tipo (dentro MULTI* no)
static void wkt_geom(GR* r, TextBuf* tb, bool swap, bool tag, int depth) {
    uint32_t t = gr_head(r);
    if (r->bad || depth > GEO_MAXDEPTH) { r->bad = true; return; }
    if (tag) tb_put(tb, GEO_NAMES[t], strlen(GEO_NAMES[t]));
    if (t == 1) { double x = gr_dbl(r), y = gr_dbl(r); tb_put(tb, "(", 1); geo_pt_txt(tb, x, y, swap, " "); tb_put(tb, ")", 1); return; }
    if (t == 2) { wkt_list(r, tb, swap); return; }
    if (t == 3) { wkt_poly(r, tb, swap); return; }
    uint32_t k = gr_count(r, 5);
    if (t == 7 && !k) { tb_put(tb, " EMPTY", 6); return; }
    tb_put(tb, "(", 1);
    for (uint32_t i = 0; i < k && !r->bad; i++) {
        if (i) tb_put(tb, ",", 1);
        wkt_geom(r, tb, swap, t == 7, depth + 1);
    }
    tb_put(tb, ")", 1);
}

// GeoJSON: numeri come i double di JSON di MySQL (1.0, 2.5); maxdec arrotonda
static void gj_num(TextBuf* tb, double d, int maxdec) {
    char b[48];
    if (maxdec >= 0 && maxdec < 17) { double m = pow(10, maxdec); d = round(d * m) / m; }
    geo_numtxt(b, sizeof(b), d);
    tb_put(tb, b, strlen(b));
    if (!strpbrk(b, ".eEni")) tb_put(tb, ".0", 2);
}

static void gj_pt(GR* r, TextBuf* tb, int maxdec, bool swap) {
    double x = gr_dbl(r), y = gr_dbl(r);
    tb_put(tb, "[", 1); gj_num(tb, swap ? y : x, maxdec); tb_put(tb, ", ", 2); gj_num(tb, swap ? x : y, maxdec); tb_put(tb, "]", 1);
}

static void gj_list(GR* r, TextBuf* tb, int maxdec, bool swap) {
    uint32_t k = gr_count(r, 16);
    tb_put(tb, "[", 1);
    for (uint32_t i = 0; i < k && !r->bad; i++) { if (i) tb_put(tb, ", ", 2); gj_pt(r, tb, maxdec, swap); }
    tb_put(tb, "]", 1);
}

static void gj_poly(GR* r, TextBuf* tb, int maxdec, bool swap) {
    uint32_t k = gr_count(r, 4);
    tb_put(tb, "[", 1);
    for (uint32_t i = 0; i < k && !r->bad; i++) { if (i) tb_put(tb, ", ", 2); gj_list(r, tb, maxdec, swap); }
    tb_put(tb, "]", 1);
}

static void gj_geom(GR* r, TextBuf* tb, int maxdec, bool swap, int depth) {
    static const char* const JN[8] = { "", "Point", "LineString", "Polygon", "MultiPoint", "MultiLineString",
                                       "MultiPolygon", "GeometryCollection" };
    uint32_t t = gr_head(r);
    if (r->bad || depth > GEO_MAXDEPTH) { r->bad = true; return; }
    tb_put(tb, "{\"type\": \"", 10); tb_put(tb, JN[t], strlen(JN[t]));
    tb_put(tb, t == 7 ? "\", \"geometries\": " : "\", \"coordinates\": ", t == 7 ? 17 : 18);
    if (t == 1) gj_pt(r, tb, maxdec, swap);
    else if (t == 2) gj_list(r, tb, maxdec, swap);
    else if (t == 3) gj_poly(r, tb, maxdec, swap);
    else {
        uint32_t k = gr_count(r, 5);
        tb_put(tb, "[", 1);
        for (uint32_t i = 0; i < k && !r->bad; i++) {
            if (i) tb_put(tb, ", ", 2);
            if (t == 7) { gj_geom(r, tb, maxdec, swap, depth + 1); continue; }
            gr_head(r);
            if (t == 4) gj_pt(r, tb, maxdec, swap); else if (t == 5) gj_list(r, tb, maxdec, swap); else gj_poly(r, tb, maxdec, swap);
        }
        tb_put(tb, "]", 1);
    }
    tb_put(tb, "}", 1);
}

// ── calcoli ──

#define PX(g, i) ((g)->xy[2 * (i)])
#define PY(g, i) ((g)->xy[2 * (i) + 1])

// 1 dentro, 0 fuori, -1 sul bordo di un anello
static int ring_pip(const Geo* g, const GRing* r, double x, double y) {
    bool in = false;
    for (int i = 0, j = r->np - 1; i < r->np; j = i++) {
        double xi = PX(g, r->p0 + i), yi = PY(g, r->p0 + i), xj = PX(g, r->p0 + j), yj = PY(g, r->p0 + j);
        double cr = (xj - xi) * (y - yi) - (yj - yi) * (x - xi);
        if (cr == 0 && x >= fmin(xi, xj) && x <= fmax(xi, xj) && y >= fmin(yi, yj) && y <= fmax(yi, yj)) return -1;
        if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
    }
    return in ? 1 : 0;
}

// punto in un poligono (anello esterno meno i buchi): 1 dentro, 0 fuori, -1 sul bordo
static int poly_pip(const Geo* g, const GPart* p, double x, double y) {
    int o = ring_pip(g, &g->rg[p->r0], x, y);
    if (o <= 0) return o;
    for (int k = 1; k < p->nr; k++) {
        int h = ring_pip(g, &g->rg[p->r0 + k], x, y);
        if (h) return h < 0 ? -1 : 0;
    }
    return 1;
}

// 1 interno, -1 bordo, 0 fuori rispetto a tutta la geometria
static int geo_pip(const Geo* g, double x, double y) {
    int best = 0;
    for (int k = 0; k < g->npa; k++) {
        const GPart* p = &g->pa[k];
        int v = 0;
        if (p->kind == 3) v = poly_pip(g, p, x, y);
        else {
            const GRing* r = &g->rg[p->r0];
            if (p->kind == 1) v = PX(g, r->p0) == x && PY(g, r->p0) == y ? 1 : 0;
            else for (int i = 0; i + 1 < r->np && !v; i++) {
                double ax = PX(g, r->p0 + i), ay = PY(g, r->p0 + i), bx = PX(g, r->p0 + i + 1), by = PY(g, r->p0 + i + 1);
                if ((bx - ax) * (y - ay) - (by - ay) * (x - ax) == 0 && x >= fmin(ax, bx) && x <= fmax(ax, bx) &&
                    y >= fmin(ay, by) && y <= fmax(ay, by))
                    v = (i == 0 && x == ax && y == ay) || (i + 2 == r->np && x == bx && y == by) ? -1 : 1;
            }
        }
        if (v == 1) return 1;
        if (v == -1) best = -1;
    }
    return best;
}

static double seg_pt(double px, double py, double ax, double ay, double bx, double by) {
    double dx = bx - ax, dy = by - ay, l = dx * dx + dy * dy;
    double t = l > 0 ? ((px - ax) * dx + (py - ay) * dy) / l : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return hypot(px - (ax + t * dx), py - (ay + t * dy));
}

static bool seg_cross(double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy) {
    double d1 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax), d2 = (bx - ax) * (dy - ay) - (by - ay) * (dx - ax);
    double d3 = (dx - cx) * (ay - cy) - (dy - cy) * (ax - cx), d4 = (dx - cx) * (by - cy) - (dy - cy) * (bx - cx);
    return ((d1 > 0) != (d2 > 0) || d1 == 0 || d2 == 0) && ((d3 > 0) != (d4 > 0) || d3 == 0 || d4 == 0) &&
           !(d1 == 0 && d2 == 0 && seg_pt(cx, cy, ax, ay, bx, by) > 0 && seg_pt(dx, dy, ax, ay, bx, by) > 0 &&
             seg_pt(ax, ay, cx, cy, dx, dy) > 0);
}

// i segmenti di g (anche degeneri per i punti): i, i+1 dentro ogni anello
static double geo_mind_seg(const Geo* a, const Geo* b) {
    double best = INFINITY;
    for (int ra = 0; ra < a->nr; ra++) for (int rb = 0; rb < b->nr; rb++) {
        const GRing* A = &a->rg[ra], * B = &b->rg[rb];
        int na = A->np > 1 ? A->np - 1 : 1, nb = B->np > 1 ? B->np - 1 : 1;
        for (int i = 0; i < na; i++) for (int j = 0; j < nb; j++) {
            int i2 = A->np > 1 ? i + 1 : i, j2 = B->np > 1 ? j + 1 : j;
            double ax = PX(a, A->p0 + i), ay = PY(a, A->p0 + i), bx = PX(a, A->p0 + i2), by = PY(a, A->p0 + i2);
            double cx = PX(b, B->p0 + j), cy = PY(b, B->p0 + j), dx = PX(b, B->p0 + j2), dy = PY(b, B->p0 + j2);
            if (seg_cross(ax, ay, bx, by, cx, cy, dx, dy)) return 0;
            double d = fmin(fmin(seg_pt(ax, ay, cx, cy, dx, dy), seg_pt(bx, by, cx, cy, dx, dy)),
                            fmin(seg_pt(cx, cy, ax, ay, bx, by), seg_pt(dx, dy, ax, ay, bx, by)));
            if (d < best) best = d;
        }
    }
    return best;
}

// distanza cartesiana: 0 se un vertice dell'una è dentro un poligono dell'altra
static double geo_dist_planar(const Geo* a, const Geo* b) {
    for (int i = 0; i < b->np; i++) if (geo_pip(a, PX(b, i), PY(b, i))) return 0;
    for (int i = 0; i < a->np; i++) if (geo_pip(b, PX(a, i), PY(a, i))) return 0;
    return geo_mind_seg(a, b);
}

#define DEG (M_PI / 180.0)

static double haversine(double lon1, double lat1, double lon2, double lat2, double rad) {
    double dlat = (lat2 - lat1) * DEG, dlon = (lon2 - lon1) * DEG;
    double h = sin(dlat / 2) * sin(dlat / 2) + cos(lat1 * DEG) * cos(lat2 * DEG) * sin(dlon / 2) * sin(dlon / 2);
    if (h > 1) h = 1;
    return 2 * rad * asin(sqrt(h));
}

// distanza geodetica sull'ellissoide WGS84 (Vincenty, inverso); per i punti quasi agli antipodi la sfera
static double vincenty(double lon1, double lat1, double lon2, double lat2) {
    const double A = 6378137.0, F = 1 / 298.257223563, B = A * (1 - F);
    double L = (lon2 - lon1) * DEG, U1 = atan((1 - F) * tan(lat1 * DEG)), U2 = atan((1 - F) * tan(lat2 * DEG));
    double sU1 = sin(U1), cU1 = cos(U1), sU2 = sin(U2), cU2 = cos(U2), lam = L, it;
    double sS = 0, cS = 0, sig = 0, ca2 = 0, c2m = 0;
    int n = 0;
    do {
        double sl = sin(lam), cl = cos(lam);
        sS = sqrt((cU2 * sl) * (cU2 * sl) + (cU1 * sU2 - sU1 * cU2 * cl) * (cU1 * sU2 - sU1 * cU2 * cl));
        if (sS == 0) return 0;
        cS = sU1 * sU2 + cU1 * cU2 * cl;
        sig = atan2(sS, cS);
        double sa = cU1 * cU2 * sl / sS;
        ca2 = 1 - sa * sa;
        c2m = ca2 != 0 ? cS - 2 * sU1 * sU2 / ca2 : 0;
        double C = F / 16 * ca2 * (4 + F * (4 - 3 * ca2));
        it = lam;
        lam = L + (1 - C) * F * sa * (sig + C * sS * (c2m + C * cS * (-1 + 2 * c2m * c2m)));
    } while (fabs(lam - it) > 1e-12 && ++n < 200);
    if (n >= 200) return haversine(lon1, lat1, lon2, lat2, 6371008.8);
    double u2 = ca2 * (A * A - B * B) / (B * B);
    double AA = 1 + u2 / 16384 * (4096 + u2 * (-768 + u2 * (320 - 175 * u2)));
    double BB = u2 / 1024 * (256 + u2 * (-128 + u2 * (74 - 47 * u2)));
    double ds = BB * sS * (c2m + BB / 4 * (cS * (-1 + 2 * c2m * c2m) - BB / 6 * c2m * (-3 + 4 * sS * sS) * (-3 + 4 * c2m * c2m)));
    return B * AA * (sig - ds);
}

static void geo_mbr(const Geo* g, double m[4]) {
    m[0] = m[1] = INFINITY; m[2] = m[3] = -INFINITY;
    for (int i = 0; i < g->np; i++) {
        m[0] = fmin(m[0], PX(g, i)); m[1] = fmin(m[1], PY(g, i));
        m[2] = fmax(m[2], PX(g, i)); m[3] = fmax(m[3], PY(g, i));
    }
}

// MBR (minx,miny,maxx,maxy) e SRID di un valore salvato, per l'indice spaziale; false se non è una geometria
// valida, è vuota o ha coordinate non finite (righe che l'indice tiene sempre come candidate)
bool geo_blob_mbr(const char* s, size_t l, double m[4], uint32_t* srid) {
    uint8_t* b = sv_try_malloc(l + 1);
    if (!b) return false;
    size_t n = sv_bin_decode(s, l, (char*)b);
    Geo g;
    memset(&g, 0, sizeof(g));
    GR r = { b, n, 4, true, false };
    bool ok = false;
    if (n >= 9) {
        *srid = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
        geo_read(&r, &g, 0, 0);
        ok = !r.bad && r.i == n && g.np > 0;
        for (int i = 0; ok && i < g.np; i++) ok = isfinite(PX(&g, i)) && isfinite(PY(&g, i));
        if (ok) geo_mbr(&g, m);
    }
    geo_free(&g);
    free(b);
    return ok;
}

static double ring_area(const Geo* g, const GRing* r) {
    double s = 0;
    for (int i = 0; i + 1 < r->np; i++) s += PX(g, r->p0 + i) * PY(g, r->p0 + i + 1) - PX(g, r->p0 + i + 1) * PY(g, r->p0 + i);
    return fabs(s) / 2;
}

// ── funzioni SQL ──

#define S(i) ev_s(&a[i])
#define I(i) ((long long)ev_as_num(&a[i]))

static bool geo_srid_arg(EvalCtx* c, EvalVal* a, int na, int i, uint32_t* srid) {
    *srid = 0;
    if (na <= i) return true;
    long long v = I(i);
    if (v < 0 || v > 4294967295LL) { ctx_error(c, "%s", "SRID value is out of range"); return false; }
    *srid = (uint32_t)v;
    return true;
}

// latitudine e longitudine nei limiti per lo SRID geografico (come l'errore di MySQL)
static bool geo_check_range(EvalCtx* c, const Geo* g, const char* f) {
    if (!geo_geographic(g->srid)) return true;
    char lo[64], m[200];
    geo_errname(lo, sizeof(lo), f);
    for (int i = 0; i < g->np; i++) {
        if (PY(g, i) < -90 || PY(g, i) > 90) {
            snprintf(m, sizeof(m), "Latitude %f is out of range in function %s. It must be within [-90.000000, 90.000000].", PY(g, i), lo);
            ctx_error(c, "%s", m); return false;
        }
        if (PX(g, i) <= -180 || PX(g, i) > 180) {
            snprintf(m, sizeof(m), "Longitude %f is out of range in function %s. It must be within (-180.000000, 180.000000].", PX(g, i), lo);
            ctx_error(c, "%s", m); return false;
        }
    }
    return true;
}

// SRID + WKB già pronti: controlla struttura e limiti e restituisce il valore
static bool geo_emit(EvalCtx* c, EvalVal* out, const char* f, WB* w) {
    if (w->oom) { free(w->p); ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
    Geo g;
    memset(&g, 0, sizeof(g));
    GR r = { w->p, w->n, 4, true, false };
    if (w->n >= 9) { g.srid = (uint32_t)w->p[0] | (uint32_t)w->p[1] << 8 | (uint32_t)w->p[2] << 16 | (uint32_t)w->p[3] << 24; geo_read(&r, &g, 0, 0); }
    bool ok = w->n >= 9 && !r.bad && r.i == w->n;
    if (!ok) geo_invalid(c, f);
    else ok = geo_check_range(c, &g, f);
    geo_free(&g);
    if (ok) geo_result(c, out, w->p, w->n); else ev_null(out);
    free(w->p);
    return true;
}

// tipo richiesto dal nome della funzione (ST_PointFromText ...), 0 = qualsiasi
static uint32_t geo_want(const char* f) {
    if (strstr(f, "MPOINT") || strstr(f, "MULTIPOINT")) return 4;
    if (strstr(f, "MLINE") || strstr(f, "MULTILINESTRING")) return 5;
    if (strstr(f, "MPOLY") || strstr(f, "MULTIPOLYGON")) return 6;
    if (strstr(f, "GEOMCOLL") || strstr(f, "GEOMETRYCOLLECTION")) return 7;
    if (strstr(f, "POINT")) return 1;
    if (strstr(f, "LINE")) return 2;
    if (strstr(f, "POLY")) return 3;
    return 0;
}

// ST_GeomFromText(wkt [, srid [, opzioni]]) e le varianti per tipo
bool geo_from_text(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint32_t srid;
    if (!geo_srid_arg(c, a, na, 1, &srid)) { ev_null(out); return true; }
    WB w = {0};
    wb_u32(&w, srid);
    WP p = { S(0), geo_geographic(srid), geo_geographic(srid), false };
    if (na > 2 && strstr(S(2), "long-lat")) p.swap = false;   // axis-order=long-lat
    uint32_t t = wp_geom(&p, &w, 0);
    wp_ws(&p);
    uint32_t want = geo_want(e->func);
    if (!t || *p.s || (want && t != want)) { free(w.p); geo_invalid(c, e->func); ev_null(out); return true; }
    return geo_emit(c, out, e->func, &w);
}

// ST_GeomFromWKB(wkb [, srid])
bool geo_from_wkb(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint32_t srid;
    if (!geo_srid_arg(c, a, na, 1, &srid)) { ev_null(out); return true; }
    const char* s = S(0);
    size_t l = strlen(s);
    WB w = {0};
    wb_u32(&w, srid);
    char* b = sv_malloc(l + 1);
    if (!b) { free(w.p); ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
    size_t n = sv_bin_decode(s, l, b);
    wb_put(&w, b, n);
    free(b);
    uint32_t want = geo_want(e->func);
    if (want && (w.n < 9 || (w.p[4] == 1 ? w.p[5] : w.p[8]) != want)) { free(w.p); geo_invalid(c, e->func); ev_null(out); return true; }
    return geo_emit(c, out, e->func, &w);
}

// POINT(x, y)
bool geo_point(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    double x = ev_as_num(&a[0]), y = ev_as_num(&a[1]);
    if (!isfinite(x) || !isfinite(y)) { geo_invalid(c, e->func); ev_null(out); return true; }
    uint8_t b[25];
    WB w = { b, 0, sizeof(b), false };
    wb_u32(&w, 0); wb_head(&w, 1); wb_dbl(&w, x); wb_dbl(&w, y);
    geo_result(c, out, b, 25);
    return true;
}

// scambia sul posto x e y di ogni punto del WKB (per lo SRID geografico in uscita: lat lon)
static void wkb_swap(GR* r, uint8_t* b, int depth) {
    uint32_t t = gr_head(r);
    if (r->bad || depth > GEO_MAXDEPTH) { r->bad = true; return; }
    uint32_t rings = 1, k;
    if (t >= 4) { k = gr_count(r, 5); for (uint32_t i = 0; i < k && !r->bad; i++) wkb_swap(r, b, depth + 1); return; }
    if (t == 3) rings = gr_count(r, 4);
    for (uint32_t q = 0; q < rings && !r->bad; q++) {
        k = t == 1 ? 1 : gr_count(r, 16);
        for (uint32_t i = 0; i < k && r->i + 16 <= r->n; i++) {
            uint8_t tmp[8];
            memcpy(tmp, b + r->i, 8); memcpy(b + r->i, b + r->i + 8, 8); memcpy(b + r->i + 8, tmp, 8);
            r->i += 16;
        }
    }
}

static bool geo_longlat(EvalVal* a, int na, int i) {
    if (na <= i) return false;
    char lo[128];
    geo_errname(lo, sizeof(lo), ev_s(&a[i]));
    return strstr(lo, "long-lat") != NULL;
}

// ST_AsText / ST_AsWKT, ST_AsGeoJSON, ST_AsBinary / ST_AsWKB
bool geo_as(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    Geo g;
    uint8_t* raw;
    size_t n;
    if (!geo_get(c, f, &a[0], &g, &raw, &n)) { ev_null(out); return true; }
    bool geo = geo_geographic(g.srid);
    geo_free(&g);
    GR r = { raw, n, 4, true, false };
    if (strstr(f, "BINARY") || strstr(f, "WKB")) {
        if (geo && !geo_longlat(a, na, 1)) wkb_swap(&r, raw, 0);
        geo_result(c, out, raw + 4, n - 4);
    } else {
        TextBuf tb = {0};
        if (strstr(f, "GEOJSON")) {
            long long md = na > 1 ? I(1) : -1;
            if (md > 16) md = 16;
            gj_geom(&r, &tb, (int)md, false, 0);
        } else wkt_geom(&r, &tb, geo && !geo_longlat(a, na, 1), true, 0);
        tb_result(c, out, &tb);
    }
    free(raw);
    return true;
}

// ST_X / ST_Y / ST_Latitude / ST_Longitude (solo lettura: la forma che imposta il valore non c'è)
bool geo_xy(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    const char* f = e->func;
    Geo g;
    if (!geo_get(c, f, &a[0], &g, NULL, NULL)) { ev_null(out); return true; }
    if (g.type != 1) { geo_free(&g); geo_invalid(c, f); ev_null(out); return true; }
    bool lat = strstr(f, "LATITUDE") != NULL, lon = strstr(f, "LONGITUDE") != NULL;
    if ((lat || lon) && !geo_geographic(g.srid)) {
        geo_free(&g);
        char lo[64], m[256];
        geo_errname(lo, sizeof(lo), f);
        snprintf(m, sizeof(m), "Function %s is only defined for geographic spatial reference systems, but one of its arguments is in SRID 0, which is not geographic.", lo);
        ctx_error(c, "%s", m); ev_null(out); return true;
    }
    // con SRID geografico ST_X è il primo asse: la latitudine
    bool first = lat || (!lon && strcmp(f, "ST_X") == 0);
    double v = geo_geographic(g.srid) ? (first ? PY(&g, 0) : PX(&g, 0)) : (first ? PX(&g, 0) : PY(&g, 0));
    geo_free(&g);
    ev_num(out, v);
    return true;
}

// ST_SRID(g) e ST_SRID(g, srid) che restituisce la geometria con un altro SRID
bool geo_srid(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    Geo g;
    uint8_t* raw;
    size_t n;
    if (!geo_get(c, e->func, &a[0], &g, &raw, &n)) { ev_null(out); return true; }
    if (na < 2) { ev_int(out, g.srid); geo_free(&g); free(raw); return true; }
    geo_free(&g);
    uint32_t s;
    if (!geo_srid_arg(c, a, na, 1, &s)) { free(raw); ev_null(out); return true; }
    raw[0] = (uint8_t)s; raw[1] = (uint8_t)(s >> 8); raw[2] = (uint8_t)(s >> 16); raw[3] = (uint8_t)(s >> 24);
    WB w = { raw, n, n, false };
    return geo_emit(c, out, e->func, &w);
}

// ST_GeometryType: POINT ... GEOMCOLLECTION (il nome di MySQL 8)
bool geo_type(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    Geo g;
    if (!geo_get(c, e->func, &a[0], &g, NULL, NULL)) { ev_null(out); return true; }
    const char* t = g.type == 7 ? "GEOMCOLLECTION" : GEO_NAMES[g.type];
    geo_free(&g);
    ev_set_text(c, out, t, strlen(t));
    return true;
}

// due geometrie con lo stesso SRID
static bool geo_get2(EvalCtx* c, const char* f, EvalVal* a, Geo* g1, Geo* g2) {
    if (!geo_get(c, f, &a[0], g1, NULL, NULL)) return false;
    if (!geo_get(c, f, &a[1], g2, NULL, NULL)) { geo_free(g1); return false; }
    if (g1->srid != g2->srid) {
        char lo[64], m[200];
        geo_errname(lo, sizeof(lo), f);
        snprintf(m, sizeof(m), "Binary geometry function %s given two geometries of different srids: %u and %u, which should have been identical.",
                 lo, (unsigned)g1->srid, (unsigned)g2->srid);
        geo_free(g1); geo_free(g2);
        ctx_error(c, "%s", m);
        return false;
    }
    return true;
}

static void geo_not_geographic(EvalCtx* c, const char* f) {
    char lo[64], m[200];
    geo_errname(lo, sizeof(lo), f);
    snprintf(m, sizeof(m), "%s(POINT, non-point) has not been implemented for geographic spatial reference systems.", lo);
    ctx_error(c, "%s", m);
}

// ST_Distance(g1, g2 [, unità]): cartesiana; con SRID 4326 geodetica fra punti (metri)
bool geo_distance(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    Geo g1, g2;
    if (!geo_get2(c, e->func, a, &g1, &g2)) { ev_null(out); return true; }
    double d;
    if (geo_geographic(g1.srid)) {
        if (g1.type != 1 || g2.type != 1) { geo_free(&g1); geo_free(&g2); geo_not_geographic(c, e->func); ev_null(out); return true; }
        d = vincenty(PX(&g1, 0), PY(&g1, 0), PX(&g2, 0), PY(&g2, 0));
    } else d = geo_dist_planar(&g1, &g2);
    geo_free(&g1); geo_free(&g2);
    ev_num(out, d);
    return true;
}

// ST_Distance_Sphere(p1, p2 [, raggio]): haversine fra punti, x = longitudine
bool geo_distance_sphere(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    Geo g1, g2;
    if (!geo_get2(c, e->func, a, &g1, &g2)) { ev_null(out); return true; }
    double rad = na > 2 ? ev_as_num(&a[2]) : 6370986.0;
    if (g1.type != 1 || g2.type != 1) {
        geo_free(&g1); geo_free(&g2);
        ctx_error(c, "%s", "st_distance_sphere(POINT, non-point) has not been implemented for Cartesian spatial reference systems.");
        ev_null(out); return true;
    }
    if (!(rad > 0)) { geo_free(&g1); geo_free(&g2); ctx_error(c, "%s", "Invalid radius provided to function st_distance_sphere: Radius must be greater than zero."); ev_null(out); return true; }
    double x1 = PX(&g1, 0), y1 = PY(&g1, 0), x2 = PX(&g2, 0), y2 = PY(&g2, 0);
    geo_free(&g1); geo_free(&g2);
    if (y1 < -90 || y1 > 90 || y2 < -90 || y2 > 90 || x1 < -180 || x1 > 180 || x2 < -180 || x2 > 180) {
        ctx_error(c, "%s", "Longitude or latitude is out of range in function st_distance_sphere.");
        ev_null(out); return true;
    }
    ev_num(out, haversine(x1, y1, x2, y2, rad));
    return true;
}

// MBRContains, MBRWithin, MBRIntersects, MBRDisjoint, MBRCovers, MBRCoveredBy, MBREquals, MBROverlaps, MBRTouches
bool geo_mbr_rel(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    const char* f = e->func;
    Geo g1, g2;
    if (!geo_get2(c, f, a, &g1, &g2)) { ev_null(out); return true; }
    double m1[4], m2[4];
    geo_mbr(&g1, m1); geo_mbr(&g2, m2);
    geo_free(&g1); geo_free(&g2);
    bool rev = strcmp(f, "MBRWITHIN") == 0 || strcmp(f, "MBRCOVEREDBY") == 0;
    double* A = rev ? m2 : m1, * B = rev ? m1 : m2;
    bool covers = A[0] <= B[0] && A[1] <= B[1] && A[2] >= B[2] && A[3] >= B[3];
    bool inter = A[0] <= B[2] && B[0] <= A[2] && A[1] <= B[3] && B[1] <= A[3];
    bool inner = A[0] < B[2] && B[0] < A[2] && A[1] < B[3] && B[1] < A[3];   // interni che si toccano
    int r;
    if (strstr(f, "CONTAINS") || strstr(f, "WITHIN")) {
        // contiene: copre e l'interno di B tocca l'interno di A (un riquadro sul bordo non basta)
        double cx = (B[0] + B[2]) / 2, cy = (B[1] + B[3]) / 2;
        r = covers && ((cx > A[0] && cx < A[2] && cy > A[1] && cy < A[3]) ||
                       ((A[0] == A[2] || A[1] == A[3]) && cx >= A[0] && cx <= A[2] && cy >= A[1] && cy <= A[3]));
    } else if (strstr(f, "COVER")) r = covers;
    else if (strstr(f, "EQUAL")) r = m1[0] == m2[0] && m1[1] == m2[1] && m1[2] == m2[2] && m1[3] == m2[3];
    else if (strstr(f, "DISJOINT")) r = !inter;
    else if (strstr(f, "TOUCHES")) r = inter && !inner;
    else if (strstr(f, "OVERLAPS")) r = inner && !covers && !(B[0] <= A[0] && B[1] <= A[1] && B[2] >= A[2] && B[3] >= A[3]);
    else r = inter;
    ev_int(out, r);
    return true;
}

// ogni punto di b dentro a (interno o bordo) e almeno uno nell'interno: approssimazione sui vertici, esatta
// per punti in poligoni e per poligoni convessi
static bool geo_contains_g(const Geo* A, const Geo* B) {
    bool interior = false;
    for (int i = 0; i < B->np; i++) {
        int v = geo_pip(A, PX(B, i), PY(B, i));
        if (!v) return false;
        if (v == 1) interior = true;
    }
    if (!interior && B->np > 1) {       // tutti i vertici sul bordo: il centro dei segmenti di B
        for (int r = 0; r < B->nr && !interior; r++)
            for (int i = 0; i + 1 < B->rg[r].np && !interior; i++) {
                int p = B->rg[r].p0 + i;
                int v = geo_pip(A, (PX(B, p) + PX(B, p + 1)) / 2, (PY(B, p) + PY(B, p + 1)) / 2);
                if (!v) return false;
                if (v == 1) interior = true;
            }
    }
    // un segmento di B non deve attraversare il bordo di A
    if (interior) for (int r = 0; r < B->nr; r++)
        for (int i = 0; i + 1 < B->rg[r].np; i++) {
            int p = B->rg[r].p0 + i;
            if (!geo_pip(A, (PX(B, p) + PX(B, p + 1)) / 2, (PY(B, p) + PY(B, p + 1)) / 2)) return false;
        }
    return interior;
}

// ST_Contains, ST_Within, ST_Intersects, ST_Disjoint, ST_Equals
bool geo_contains(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    const char* f = e->func;
    Geo g1, g2;
    if (!geo_get2(c, f, a, &g1, &g2)) { ev_null(out); return true; }
    int r;
    if (strstr(f, "WITHIN")) r = geo_contains_g(&g2, &g1);
    else if (strstr(f, "CONTAINS")) r = geo_contains_g(&g1, &g2);
    else if (strstr(f, "EQUALS")) r = geo_contains_g(&g1, &g2) && geo_contains_g(&g2, &g1);
    else {
        bool in = geo_dist_planar(&g1, &g2) == 0;
        r = strstr(f, "DISJOINT") ? !in : in;
    }
    geo_free(&g1); geo_free(&g2);
    ev_int(out, r);
    return true;
}

// ST_Area (poligoni: esterno meno i buchi), ST_Length (linee), cartesiane
bool geo_measure(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    const char* f = e->func;
    Geo g;
    if (!geo_get(c, f, &a[0], &g, NULL, NULL)) { ev_null(out); return true; }
    bool area = strstr(f, "AREA") != NULL;
    double s = 0;
    for (int k = 0; k < g.npa; k++) {
        const GPart* p = &g.pa[k];
        if (area && p->kind == 3)
            for (int q = 0; q < p->nr; q++) s += (q ? -1 : 1) * ring_area(&g, &g.rg[p->r0 + q]);
        if (!area && p->kind == 2) {
            const GRing* r = &g.rg[p->r0];
            for (int i = 0; i + 1 < r->np; i++) {
                if (geo_geographic(g.srid)) s += vincenty(PX(&g, r->p0 + i), PY(&g, r->p0 + i), PX(&g, r->p0 + i + 1), PY(&g, r->p0 + i + 1));
                else s += hypot(PX(&g, r->p0 + i + 1) - PX(&g, r->p0 + i), PY(&g, r->p0 + i + 1) - PY(&g, r->p0 + i));
            }
        }
    }
    bool ok = area ? (g.type == 3 || g.type == 6 || g.type == 7) : (g.type == 2 || g.type == 5);
    geo_free(&g);
    if (!ok && !area) { geo_invalid(c, f); ev_null(out); return true; }
    ev_num(out, s);
    return true;
}
