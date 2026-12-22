// Instradamento ortogonale delle relazioni ER: vedi er_route.h.
// La griglia ha una linea per ogni lato di ostacolo, per ogni uscita delle porte e per le corsie a ±8
// dai tratti già tracciati, più una linea a metà fra due vicine: così basta vietare i nodi dentro gli
// ostacoli perché anche i lati che li attraversano siano vietati.
#include "er_route.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define C_BEND  40.0f
#define C_CROSS 60.0f
#define C_OVER  150.0f
#define LANE    8.0f
#define MAXNODES 60000

typedef struct { float* v; int n, cap; } FVec;

static void fv_add(FVec* a, float x) {
    if (a->n == a->cap) {
        int cap = a->cap ? a->cap * 2 : 64;
        float* nv = realloc(a->v, (size_t)cap * sizeof(float));
        if (!nv) return;
        a->v = nv; a->cap = cap;
    }
    a->v[a->n++] = x;
}

static int fcmp(const void* a, const void* b) {
    float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y;
}

// ordina, toglie i valori fuori da [lo, hi] e quelli a meno di 0.5 dal precedente, poi aggiunge i punti medi
static void fv_finish(FVec* a, float lo, float hi) {
    qsort(a->v, (size_t)a->n, sizeof(float), fcmp);
    int m = 0;
    for (int i = 0; i < a->n; i++) {
        float x = a->v[i];
        if (x < lo || x > hi) continue;
        if (m && x - a->v[m - 1] < 0.005f) continue;   // stesso margine di fv_find: ogni valore resta trovabile e le porte esatte
        a->v[m++] = x;
    }
    a->n = m;
    for (int i = 0; i + 1 < m; i++)   // metà solo se c'è spazio, così non cade vicino a un altro valore
        if (a->v[i + 1] - a->v[i] >= 2) fv_add(a, (a->v[i] + a->v[i + 1]) * 0.5f);
    qsort(a->v, (size_t)a->n, sizeof(float), fcmp);
}

// indice del valore uguale a x (entro 0.005), -1 se manca
static int fv_find(const FVec* a, float x) {
    int lo = 0, hi = a->n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (a->v[mid] < x - 0.005f) lo = mid + 1;
        else if (a->v[mid] > x + 0.005f) hi = mid - 1;
        else return mid;
    }
    return -1;
}

// primo indice con valore > x (strettamente)
static int fv_upper(const FVec* a, float x) {
    int lo = 0, hi = a->n;
    while (lo < hi) { int mid = (lo + hi) / 2; if (a->v[mid] <= x) lo = mid + 1; else hi = mid; }
    return lo;
}

typedef struct {
    FVec xs, ys;
    int nx, ny;
    unsigned char* blk;            // nodo dentro un ostacolo
    unsigned char *hc, *ho;        // lato orizzontale (i,j)->(i+1,j): incroci, sovrapposizioni
    unsigned char *vc, *vo;        // lato verticale (i,j)->(i,j+1)
} Grid;

static void grid_free(Grid* g) {
    free(g->xs.v); free(g->ys.v); free(g->blk); free(g->hc); free(g->ho); free(g->vc); free(g->vo);
    memset(g, 0, sizeof *g);
}

static void bump(unsigned char* c) { if (*c < 255) (*c)++; }

static int grid_build(Grid* g, const ErBox* obs, int nobs, const ErSeg* segs, int nsegs,
                      const ErPort* src, int nsrc, const ErPort* dst, int ndst, float stub, float margin, int lanes) {
    memset(g, 0, sizeof *g);
    float wx0 = 1e30f, wy0 = 1e30f, wx1 = -1e30f, wy1 = -1e30f;
    for (int k = 0; k < nsrc + ndst; k++) {
        const ErPort* p = k < nsrc ? &src[k] : &dst[k - nsrc];
        float sx = p->x + (float)p->dir * stub;
        wx0 = fminf(wx0, sx); wx1 = fmaxf(wx1, sx); wy0 = fminf(wy0, p->y); wy1 = fmaxf(wy1, p->y);
        fv_add(&g->xs, sx); fv_add(&g->ys, p->y);
    }
    wx0 -= margin; wy0 -= margin; wx1 += margin; wy1 += margin;
    fv_add(&g->xs, wx0); fv_add(&g->xs, wx1); fv_add(&g->ys, wy0); fv_add(&g->ys, wy1);
    for (int k = 0; k < nobs; k++) {
        const ErBox* b = &obs[k];
        if (b->x1 < wx0 || b->x0 > wx1 || b->y1 < wy0 || b->y0 > wy1) continue;
        fv_add(&g->xs, b->x0); fv_add(&g->xs, b->x1); fv_add(&g->ys, b->y0); fv_add(&g->ys, b->y1);
    }
    for (int k = 0; k < (lanes ? nsegs : 0); k++) {
        const ErSeg* s = &segs[k];
        if (fmaxf(s->x0, s->x1) < wx0 || fminf(s->x0, s->x1) > wx1 || fmaxf(s->y0, s->y1) < wy0 || fminf(s->y0, s->y1) > wy1) continue;
        if (fabsf(s->x0 - s->x1) < 0.5f) { fv_add(&g->xs, s->x0 - LANE); fv_add(&g->xs, s->x0 + LANE); }
        else { fv_add(&g->ys, s->y0 - LANE); fv_add(&g->ys, s->y0 + LANE); }
    }
    fv_finish(&g->xs, wx0, wx1);
    fv_finish(&g->ys, wy0, wy1);
    g->nx = g->xs.n; g->ny = g->ys.n;
    if (g->nx < 2 || g->ny < 2 || (long)g->nx * g->ny > MAXNODES) return 0;
    size_t nn = (size_t)g->nx * (size_t)g->ny;
    g->blk = calloc(nn, 1); g->hc = calloc(nn, 1); g->ho = calloc(nn, 1); g->vc = calloc(nn, 1); g->vo = calloc(nn, 1);
    if (!g->blk || !g->hc || !g->ho || !g->vc || !g->vo) return 0;
    for (int k = 0; k < nobs; k++) {   // nodi strettamente dentro
        const ErBox* b = &obs[k];
        int i0 = fv_upper(&g->xs, b->x0 + 0.25f), i1 = fv_upper(&g->xs, b->x1 - 0.25f);
        int j0 = fv_upper(&g->ys, b->y0 + 0.25f), j1 = fv_upper(&g->ys, b->y1 - 0.25f);
        for (int j = j0; j < j1; j++) memset(g->blk + (size_t)j * g->nx + i0, 1, (size_t)(i1 > i0 ? i1 - i0 : 0));
    }
    return 1;
}

// incroci e sovrapposizioni con i tratti già tracciati, contati sui lati della griglia
static void grid_marks(Grid* g, const ErSeg* segs, int nsegs) {
    for (int k = 0; k < nsegs; k++) {
        const ErSeg* s = &segs[k];
        int vert = fabsf(s->x0 - s->x1) < 0.5f;
        const FVec* along = vert ? &g->ys : &g->xs;    // asse lungo il tratto
        const FVec* across = vert ? &g->xs : &g->ys;   // asse su cui il tratto sta fermo
        float c = vert ? s->x0 : s->y0;
        float a0 = vert ? fminf(s->y0, s->y1) : fminf(s->x0, s->x1);
        float a1 = vert ? fmaxf(s->y0, s->y1) : fmaxf(s->x0, s->x1);
        int nal = along->n, nac = across->n;
        // lati perpendicolari che il tratto taglia: quelli fra across[i] e across[i+1] che contengono c
        int i = fv_upper(across, c) - 1;
        if (i >= 0 && i + 1 < nac)
            for (int j = fv_upper(along, a0); j < nal && along->v[j] < a1; j++) {
                size_t at = vert ? (size_t)j * g->nx + i : (size_t)i * g->nx + j;
                bump(vert ? &g->hc[at] : &g->vc[at]);
            }
        // lati paralleli sulla stessa linea (entro 1 px), dentro il tratto
        for (int q = fv_upper(across, c - 1.0f); q < nac && across->v[q] < c + 1.0f; q++)
            for (int j = fv_upper(along, a0 - 0.5f); j + 1 < nal && along->v[j + 1] <= a1 + 0.5f; j++) {
                size_t at = vert ? (size_t)j * g->nx + q : (size_t)q * g->nx + j;
                bump(vert ? &g->vo[at] : &g->ho[at]);
            }
    }
}

typedef struct { float f; int s; } HItem;
typedef struct { HItem* a; int n, cap; } Heap;

static int heap_push(Heap* h, float f, int s) {
    if (h->n == h->cap) {
        int cap = h->cap ? h->cap * 2 : 1024;
        HItem* na = realloc(h->a, (size_t)cap * sizeof(HItem));
        if (!na) return 0;
        h->a = na; h->cap = cap;
    }
    int i = h->n++;
    while (i > 0 && h->a[(i - 1) / 2].f > f) { h->a[i] = h->a[(i - 1) / 2]; i = (i - 1) / 2; }
    h->a[i] = (HItem){ f, s };
    return 1;
}

static HItem heap_pop(Heap* h) {
    HItem top = h->a[0], last = h->a[--h->n];
    int i = 0;
    for (;;) {
        int c = 2 * i + 1;
        if (c >= h->n) break;
        if (c + 1 < h->n && h->a[c + 1].f < h->a[c].f) c++;
        if (h->a[c].f >= last.f) break;
        h->a[i] = h->a[c]; i = c;
    }
    if (h->n) h->a[i] = last;
    return top;
}

static const int DX[4] = { 1, -1, 0, 0 }, DY[4] = { 0, 0, 1, -1 };   // 0 +x, 1 -x, 2 +y, 3 -y

float er_route_cost(const float (*pts)[2], int n) {
    float c = 0;
    for (int s = 0; s + 1 < n; s++) {
        c += fabsf(pts[s + 1][0] - pts[s][0]) + fabsf(pts[s + 1][1] - pts[s][1]);
        if (s > 0) c += C_BEND;
    }
    return c;
}

// distanza di Manhattan più corta verso uno dei nodi d'arrivo
static float heur(const Grid* g, const int* tn, int nt, int node) {
    float b = INFINITY, x = g->xs.v[node % g->nx], y = g->ys.v[node / g->nx];
    for (int t = 0; t < nt; t++) b = fminf(b, fabsf(x - g->xs.v[tn[t] % g->nx]) + fabsf(y - g->ys.v[tn[t] / g->nx]));
    return b;
}

// risale da st alla porta di partenza e scrive porta, nodi, porta d'arrivo senza i punti allineati
static int unwind(const Grid* g, const int* from, int st, const ErPort* to, const ErPort* src, float (*pts)[2], int max) {
    int cnt = 0;
    for (int s = st; s >= 0; s = from[s]) cnt++;
    float (*raw)[2] = malloc((size_t)(cnt + 2) * sizeof *raw);
    if (!raw) return 0;
    int m = cnt + 2, s = st, at = cnt;
    raw[m - 1][0] = to->x; raw[m - 1][1] = to->y;
    for (; s >= 0; s = from[s]) {
        raw[at][0] = g->xs.v[(s / 4) % g->nx]; raw[at][1] = g->ys.v[(s / 4) / g->nx];
        if (from[s] < 0) { const ErPort* p = &src[-1 - from[s]]; raw[0][0] = p->x; raw[0][1] = p->y; }
        at--;
    }
    int n = 0;
    for (int k = 0; k < m; k++) {
        if (n && fabsf(raw[k][0] - pts[n - 1][0]) < 0.01f && fabsf(raw[k][1] - pts[n - 1][1]) < 0.01f) continue;
        if (n >= 2) {   // tre punti sulla stessa retta: il medio non serve
            float (*a)[2] = &pts[n - 2], (*b)[2] = &pts[n - 1];
            if ((fabsf((*a)[0] - (*b)[0]) < 0.01f && fabsf((*b)[0] - raw[k][0]) < 0.01f)
             || (fabsf((*a)[1] - (*b)[1]) < 0.01f && fabsf((*b)[1] - raw[k][1]) < 0.01f)) { n--; }
        }
        if (n >= max) { free(raw); return 0; }
        pts[n][0] = raw[k][0]; pts[n][1] = raw[k][1]; n++;
    }
    free(raw);
    return n;
}

// A* sugli stati nodo*4+direzione; scrive in pts la spezzata trovata e restituisce i punti, 0 se nessuna
static int search(const Grid* g, const ErPort* src, int nsrc, const ErPort* dst, int ndst,
                  float stub, float (*pts)[2], int max) {
    int nx = g->nx, nn = nx * g->ny, ns = nn * 4;
    int tn[8], td[8], tp[8], nt = 0;           // nodo d'arrivo, direzione dovuta, porta
    for (int k = 0; k < ndst && nt < 8; k++) {
        int i = fv_find(&g->xs, dst[k].x + (float)dst[k].dir * stub), j = fv_find(&g->ys, dst[k].y);
        if (i < 0 || j < 0 || g->blk[j * nx + i]) continue;
        tn[nt] = j * nx + i; td[nt] = dst[k].dir > 0 ? 1 : 0; tp[nt++] = k;
    }
    if (!nt) return 0;
    float* gc = malloc((size_t)ns * sizeof(float));
    int* from = malloc((size_t)ns * sizeof(int));
    Heap h = { 0 };
    int n = 0;
    if (!gc || !from) goto out;
    for (int s = 0; s < ns; s++) gc[s] = INFINITY;
    for (int k = 0; k < nsrc; k++) {
        int i = fv_find(&g->xs, src[k].x + (float)src[k].dir * stub), j = fv_find(&g->ys, src[k].y);
        if (i < 0 || j < 0 || g->blk[j * nx + i]) continue;
        int st = (j * nx + i) * 4 + (src[k].dir > 0 ? 0 : 1);
        if (gc[st] <= 0) continue;
        gc[st] = 0; from[st] = -1 - k;
        heap_push(&h, heur(g, tn, nt, j * nx + i), st);
    }
    float best = INFINITY; int bs = -1, bt = -1;
    while (h.n) {
        HItem it = heap_pop(&h);
        if (it.f >= best) break;
        int st = it.s, node = st / 4, d = st % 4;
        float gs = gc[st];
        if (it.f > gs + heur(g, tn, nt, node) + 0.01f) continue;           // voce vecchia
        for (int t = 0; t < nt; t++)
            if (tn[t] == node && d != (td[t] ^ 1)) {           // arrivare dalla parte opposta vorrebbe dire tornare indietro
                float tot = gs + (d == td[t] ? 0 : C_BEND);
                if (tot < best) { best = tot; bs = st; bt = t; }
            }
        int i = node % nx, j = node / nx;
        for (int d2 = 0; d2 < 4; d2++) {
            if (d2 == (d ^ 1)) continue;
            int i2 = i + DX[d2], j2 = j + DY[d2];
            if (i2 < 0 || j2 < 0 || i2 >= nx || j2 >= g->ny) continue;
            int n2 = j2 * nx + i2;
            if (g->blk[n2]) continue;
            int e = d2 < 2 ? j * nx + (i2 < i ? i2 : i) : (j2 < j ? j2 : j) * nx + i;
            float len = d2 < 2 ? fabsf(g->xs.v[i2] - g->xs.v[i]) : fabsf(g->ys.v[j2] - g->ys.v[j]);
            float c = gs + len + (d2 != d ? C_BEND : 0)
                    + C_CROSS * (d2 < 2 ? g->hc[e] : g->vc[e]) + C_OVER * (d2 < 2 ? g->ho[e] : g->vo[e]);
            int s2 = n2 * 4 + d2;
            if (c < gc[s2]) { gc[s2] = c; from[s2] = st; if (!heap_push(&h, c + heur(g, tn, nt, n2), s2)) goto out; }
        }
    }
    if (bs >= 0) n = unwind(g, from, bs, &dst[tp[bt]], src, pts, max);
out:
    free(gc); free(from); free(h.a);
    return n;
}

int er_route(const ErBox* obs, int nobs, const ErSeg* segs, int nsegs,
             const ErPort* src, int nsrc, const ErPort* dst, int ndst,
             float stub, float (*pts)[2], int max) {
    // senza corsie la griglia è più rada: le linee vicine si toccano di più, ma lo schema fitto si instrada
    static const float margins[4] = { 120.0f, 120.0f, 400.0f, 400.0f };
    for (int m = 0; m < 4; m++) {
        Grid g;
        int n = 0;
        if (grid_build(&g, obs, nobs, segs, nsegs, src, nsrc, dst, ndst, stub, margins[m], !(m & 1))) {
            grid_marks(&g, segs, nsegs);
            n = search(&g, src, nsrc, dst, ndst, stub, pts, max);
        }
        grid_free(&g);
        if (n) return n;
    }
    return 0;
}
