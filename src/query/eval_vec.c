/*
SCOPO: tipo VECTOR (MO4) e ricerca per similarità. VECTOR(N) è una colonna TEXT con il tipo scritto "vector(N)"; il
       valore è il testo "[1,2.5,-3]" (al più N numeri finiti, N fino a 16383, 2048 se manca, come MySQL 9).
       Funzioni di MySQL (STRING_TO_VECTOR, VECTOR_TO_STRING, VECTOR_DIM, DISTANCE) e di MariaDB (VEC_FROMTEXT,
       VEC_TOTEXT, VEC_DISTANCE_EUCLIDEAN, VEC_DISTANCE_COSINE). La ricerca dei k più vicini è
       ORDER BY VEC_DISTANCE_COSINE(v, '[...]') LIMIT k.
       shortcut: il valore resta testo (non i float32 binari di MySQL) e ogni distanza rilegge il testo, la ricerca
       guarda tutte le righe (niente indice HNSW); passare a float32 binari e a un indice HNSW se servono tabelle RAG
       grandi (milioni di righe).
*/
#include "exec_int.h"
#include <math.h>

#define VEC_MAX_DIM 16383

// numeri del vettore in out (al più cap; out NULL = solo conta); -1 se il testo non è un vettore
int vec_parse(const char* s, float* out, int cap) {
    while (isspace((unsigned char)*s)) s++;
    if (*s++ != '[') return -1;
    while (isspace((unsigned char)*s)) s++;
    int n = 0;
    if (*s == ']') goto end;
    for (;;) {
        char* e;
        double d = strtod(s, &e);
        float f = (float)d;
        if (e == s || !isfinite(f) || n >= VEC_MAX_DIM) return -1;
        if (out && n < cap) out[n] = f;
        n++;
        s = e;
        while (isspace((unsigned char)*s)) s++;
        if (*s == ']') break;
        if (*s++ != ',') return -1;
    }
end:
    s++;
    while (isspace((unsigned char)*s)) s++;
    return *s ? -1 : n;
}

// N della colonna "vector(N)" (2048 se manca); 0 se la colonna non è un vettore
int vec_column_dim(const Column* c) {
    if (c->type != SV_TYPE_TEXT || strncasecmp(c->sqltype, "vector", 6)) return 0;
    const char* p = c->sqltype + 6;
    return *p == '(' ? atoi(p + 1) : 2048;
}

// testo -> vettore in memoria (da liberare); NULL con l'errore già detto
static float* vec_get(EvalCtx* c, EvalVal* v, int* n) {
    const char* s = ev_s(v);
    *n = vec_parse(s, NULL, 0);
    if (*n < 0) { ctx_error(c, "%s", "Data cannot be converted to a valid vector"); return NULL; }
    float* f = malloc(sizeof(float) * (size_t)(*n ? *n : 1));
    if (!f) { ctx_error(c, "%s", "Out of memory"); return NULL; }
    vec_parse(s, f, *n);
    return f;
}

static void vec_out(EvalCtx* c, EvalVal* out, const float* f, int n, const char* fmt) {
    TextBuf tb = {0};
    tb_put(&tb, "[", 1);
    for (int i = 0; i < n; i++) {
        char b[32];
        int k = snprintf(b, sizeof(b), "%s", i ? "," : "");
        k += snprintf(b + k, sizeof(b) - (size_t)k, fmt, (double)f[i]);
        tb_put(&tb, b, (size_t)k);
    }
    tb_put(&tb, "]", 1);
    tb_result(c, out, &tb);
}

static bool vec_text(EvalCtx* c, EvalVal* out, EvalVal* a, const char* fmt) {
    int n;
    float* f = vec_get(c, a, &n);
    if (!f) return true;
    vec_out(c, out, f, n, fmt);
    free(f);
    return true;
}

// STRING_TO_VECTOR / VEC_FROMTEXT: controlla e scrive il vettore in forma canonica
bool vec_fromtext(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) { (void)e; (void)na; return vec_text(c, out, a, "%.7g"); }
// VECTOR_TO_STRING: come MySQL, [1.00000e+00,...]
bool vec_tostring(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) { (void)e; (void)na; return vec_text(c, out, a, "%.5e"); }

bool vec_dim(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)e; (void)na;
    int n = vec_parse(ev_s(a), NULL, 0);
    if (n < 0) ctx_error(c, "%s", "Data cannot be converted to a valid vector");
    else ev_int(out, n);
    return true;
}

enum { VD_EUCLID, VD_COSINE, VD_DOT };

static bool vec_dist(EvalCtx* c, EvalVal* out, EvalVal* a, int kind) {
    int n1, n2;
    float* x = vec_get(c, &a[0], &n1);
    if (!x) return true;
    float* y = vec_get(c, &a[1], &n2);
    if (!y) { free(x); return true; }
    if (n1 != n2) { char m[64]; snprintf(m, sizeof(m), "%d and %d", n1, n2); ctx_error(c, "Vector dimensions differ: %s", m); }
    else {
        double s = 0, nx = 0, ny = 0;
        for (int i = 0; i < n1; i++) {
            double p = x[i], q = y[i];
            if (kind == VD_EUCLID) s += (p - q) * (p - q);
            else { s += p * q; nx += p * p; ny += q * q; }
        }
        if (kind == VD_EUCLID) ev_num(out, sqrt(s));
        else if (kind == VD_DOT) ev_num(out, s);
        else if (nx == 0 || ny == 0) ev_null(out);          // vettore nullo: la distanza coseno non esiste
        else ev_num(out, 1.0 - s / (sqrt(nx) * sqrt(ny)));
    }
    free(x);
    free(y);
    return true;
}

bool vec_distance_euclidean(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) { (void)e; (void)na; return vec_dist(c, out, a, VD_EUCLID); }
bool vec_distance_cosine(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) { (void)e; (void)na; return vec_dist(c, out, a, VD_COSINE); }

// DISTANCE(a, b, 'COSINE' | 'EUCLIDEAN' | 'DOT') di MySQL 9
bool vec_distance(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)e; (void)na;
    const char* m = ev_s(&a[2]);
    int kind = !strcasecmp(m, "EUCLIDEAN") ? VD_EUCLID : !strcasecmp(m, "COSINE") ? VD_COSINE : !strcasecmp(m, "DOT") ? VD_DOT : -1;
    if (kind < 0) { ctx_error(c, "DISTANCE: unknown metric '%.40s' (COSINE, EUCLIDEAN or DOT)", m); return true; }
    return vec_dist(c, out, a, kind);
}
