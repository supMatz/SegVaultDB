/*
SCOPO: funzioni finestra (OVER, PARTITION BY, frame ROWS / RANGE) sulle unità di una SELECT.
       Diviso da select.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"
#include "select_sort.h"

// ── funzioni finestra ──
// Le unità vengono ordinate per (PARTITION BY, ORDER BY). Con ORDER BY il frame va dall'inizio
// della partizione alla riga corrente compresi i suoi pari (righe con le stesse chiavi), come il
// RANGE predefinito di SQL; senza ORDER BY è l'intera partizione.
//
// L'ordinamento passa da XSort (in memoria se le righe stanno nel budget di un run, altrimenti su
// file temporanei) e le righe ordinate arrivano una alla volta: ROW_NUMBER / RANK / DENSE_RANK non
// tengono nulla, gli aggregati senza frame tengono il gruppo di pari corrente, le altre funzioni
// la partizione corrente. La memoria è quindi un run di XSort più la partizione più grande, oltre
// ai risultati (vals).
//
// Riga ordinata: [unità][argomenti 1..A][chiavi PARTITION BY, ORDER BY], A = min(nargs, 3).

static bool keys_equal(const SortKey* x, const SortKey* y, int from, int to) {
    for (int k = from; k < to; k++) if (key_cmp(&x[k], &y[k])) return false;
    return true;
}

void oval_copy(SortKey* dst, const SortKey* src) {
    free(dst->str);
    *dst = *src;
    dst->str = src->str ? sv_strdup(src->str) : NULL;
}

enum { WM_RANK, WM_PEERS, WM_PART };   // senza buffer / gruppo di pari / partizione

typedef struct { int64_t count, isum; double dsum; bool all_int, overflow, has_best; SortKey best;
                 Dec ddec; bool any_dec, dec_bad; int scale; } WinAcc;

typedef struct {
    const WindowSpec* ws;
    const char*       f;
    const ASTExpr*    w;
    EvalCtx*          ec;
    int               A, K, S;          // argomenti, chiavi, colonne di una riga
    SortKey*          vals;
    bool              star, aggregate, framed;
    int               mode;
    ORows             buf;              // partizione (o gruppo di pari) corrente
    int*              dq;               // coda monotona di MIN / MAX nei frame
    int               dqcap;
    int64_t           seen, gstart, dense;
    SortKey*          ref;              // chiavi del gruppo di pari corrente (WM_RANK)
    bool              have_ref;
    WinAcc            acc;
} WinRun;

static const SortKey k_zero;           // argomento assente (come uno slot mai valorizzato)
#define WKEY(rows, r)    ((rows) + (size_t)(r) * (size_t)c->S + 1 + c->A)
#define WARG(rows, r, a) ((a) < c->A ? (rows) + (size_t)(r) * (size_t)c->S + 1 + (a) : &k_zero)
#define WOUT(rows, r)    (&c->vals[(rows)[(size_t)(r) * (size_t)c->S].inum])

static void wacc_reset(WinAcc* a) {
    free(a->best.str);
    memset(a, 0, sizeof(*a));
    a->all_int = true;
}

// decimale esatto di un valore conservato (decimale o intero)
static bool key_get_dec(const SortKey* v, Dec* d) {
    if (v->null || !v->is_num) return false;
    if (v->is_int) { dec_from_i64(v->inum, d); return true; }
    return v->is_dec && v->str && dec_parse(v->str, d);
}

static void wacc_add(WinAcc* a, const char* f, const SortKey* v, bool star) {
    if (star) { a->count++; return; }
    if (v->null) return;
    a->count++;
    if (!strcmp(f, "SUM") || !strcmp(f, "AVG")) {
        Dec vd;
        if (a->count == 1) dec_from_i64(0, &a->ddec);
        if (!a->dec_bad && key_get_dec(v, &vd)) {
            if (v->is_dec) a->any_dec = true;
            if (vd.scale > a->scale) a->scale = vd.scale;
            if (!dec_add(&a->ddec, &vd, &a->ddec)) a->dec_bad = true;
        } else a->dec_bad = true;
        a->dsum += v->is_num ? v->num : 0;
        if (v->is_int && !a->overflow) { if (__builtin_add_overflow(a->isum, v->inum, &a->isum)) a->overflow = true; }
        else a->all_int = false;
    } else if (!strcmp(f, "MIN") || !strcmp(f, "MAX")) {
        int c = a->has_best ? key_cmp(v, &a->best) : 0;
        if (!a->has_best || (f[1] == 'I' ? c < 0 : c > 0)) { oval_copy(&a->best, v); a->has_best = true; }
    }
}

static void wacc_result(const WinAcc* a, const char* f, SortKey* out) {
    free(out->str);
    memset(out, 0, sizeof(*out));
    out->is_dec = false;
    if (!strcmp(f, "COUNT")) { out->is_num = out->is_int = true; out->inum = a->count; out->num = (double)a->count; return; }
    if (a->count == 0) { out->null = true; return; }
    if (!strcmp(f, "SUM") && a->all_int && !a->overflow) { out->is_num = out->is_int = true; out->inum = a->isum; out->num = (double)a->isum; return; }
    if (((a->any_dec && !strcmp(f, "SUM")) || ((a->any_dec || (a->all_int && !a->overflow)) && !strcmp(f, "AVG"))) && !a->dec_bad) {   // decimali (e AVG di interi): esatti
        Dec r = a->ddec, cnt;
        dec_from_i64(a->count, &cnt);
        if (!strcmp(f, "SUM") || dec_div(&a->ddec, &cnt, a->scale + DEC_DIV_INC, &r)) {
            char t[DEC_LIMBS * 9 + 80];
            dec_format(&r, t, sizeof(t));
            out->is_num = true; out->is_dec = true; out->num = dec_to_double(&r); out->str = sv_strdup(t);
            return;
        }
    }
    if (!strcmp(f, "SUM")) { out->is_num = true; out->num = a->dsum; return; }
    if (!strcmp(f, "AVG")) { out->is_num = true; out->num = a->dsum / (double)a->count; return; }
    if (a->has_best) oval_copy(out, &a->best);
    else out->null = true;
}

// valore numerico della chiave di ORDER BY per i frame RANGE con distanza (date: secondi); false se NULL
static bool range_key(const SortKey* k, bool time, double* out) {
    if (k->null) return false;
    if (!time) {
        if (k->is_num) { *out = k->num; return true; }
        return k->str && text_is_number(k->str, out);
    }
    MyDT t;
    if (!k->str || !mydt_parse(k->str, &t) || !t.has_date) return false;
    int64_t y = t.y - (t.mo <= 2), era = (y >= 0 ? y : y - 399) / 400;   // giorni dal 1970-01-01 (calendario civile)
    int64_t yoe = y - era * 400, mp = (t.mo + 9) % 12, doy = (153 * mp + 2) / 5 + t.d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy, days = era * 146097 + doe - 719468;
    *out = (double)(days * 86400 + t.h * 3600 + t.mi * 60 + t.s);
    return true;
}

// Funzione finestra con un frame esplicito su una partizione di n righe ordinate.
// Gli estremi del frame [lo, hi] non diminuiscono mai passando alla riga successiva: il
// frame "scorre" e ogni riga entra ed esce una volta sola (somme e conteggi aggiornati,
// MIN / MAX con una coda monotona), quindi il costo è lineare anche con frame grandi.
static void window_frame(const WinRun* c, const SortKey* rows, int n) {
    #define KEY(r) WKEY(rows, r)
    #define ARG(r) WARG(rows, r, 0)
    const WindowSpec* ws = c->ws;
    const char* f = c->f;
    bool star = c->star;
    int K = c->K, start = 0, end = n, *dq = c->dq;
    bool is_min = !strcmp(f, "MIN"), is_max = !strcmp(f, "MAX");
    int64_t count = 0, isum = 0;
    double dsum = 0;
    int nonint = 0;
    bool overflow = false;
    int qh = 0, qt = 0;                         // coda monotona di MIN / MAX: dq[qh..qt)
    int cl = start, ch = start - 1;             // frame attuale [cl, ch]
    int pg = start, pge = start;                // gruppo di pari della riga (RANGE)
    // RANGE n PRECEDING / FOLLOWING: estremi per valore della chiave (che cresce con r, anche con DESC
    // contando il segno); le righe con la chiave NULL formano un gruppo a parte
    bool by_value = ws->frame == FRAME_RANGE && (ws->fs == FB_PREC || ws->fs == FB_FOLL || ws->fe == FB_PREC || ws->fe == FB_FOLL);
    double sgn = ws->nord > 0 && ws->desc[0] ? -1.0 : 1.0;
    int va = start, vb = start;                 // righe con la chiave non NULL: [va, vb)
    if (by_value) {
        double x;
        while (va < end && !range_key(&KEY(va)[ws->npart], ws->range_time, &x)) va++;
        vb = va;
        while (vb < end && range_key(&KEY(vb)[ws->npart], ws->range_time, &x)) vb++;
    }
    int lp = va, hp = va - 1;                   // estremi che avanzano
    #define RV(i) (range_key(&KEY(i)[ws->npart], ws->range_time, &rvtmp), sgn * rvtmp)
    double rvtmp = 0;
    for (int r = start; r < end; r++) {
        if (r >= pge) {
            pg = r;
            pge = r + 1;
            while (pge < end && keys_equal(KEY(pg), KEY(pge), ws->npart, K)) pge++;
        }
        int64_t lo, hi;
        if (by_value) {
            double cv;
            if (r < va || r >= vb || !range_key(&KEY(r)[ws->npart], ws->range_time, &cv)) { lo = pg; hi = pge - 1; }
            else {
                cv *= sgn;
                if (ws->fs == FB_UNB_PREC) lo = start;
                else if (ws->fs == FB_CURRENT) lo = pg;
                else {
                    double target = ws->fs == FB_PREC ? cv - (double)ws->fs_off : cv + (double)ws->fs_off;
                    while (lp < vb && RV(lp) < target) lp++;
                    lo = lp;
                }
                if (ws->fe == FB_UNB_FOLL) hi = end - 1;
                else if (ws->fe == FB_CURRENT) hi = pge - 1;
                else {
                    double target = ws->fe == FB_PREC ? cv - (double)ws->fe_off : cv + (double)ws->fe_off;
                    while (hp + 1 < vb && RV(hp + 1) <= target) hp++;
                    hi = hp;
                }
            }
            goto have_bounds;
        }
        switch (ws->fs) {
            case FB_UNB_PREC: lo = start; break;
            case FB_PREC:     lo = (int64_t)r - ws->fs_off; break;
            case FB_FOLL:     lo = (int64_t)r + ws->fs_off; break;
            default:          lo = ws->frame == FRAME_RANGE ? pg : r; break;
        }
        switch (ws->fe) {
            case FB_UNB_FOLL: hi = end - 1; break;
            case FB_PREC:     hi = (int64_t)r - ws->fe_off; break;
            case FB_FOLL:     hi = (int64_t)r + ws->fe_off; break;
            default:          hi = ws->frame == FRAME_RANGE ? pge - 1 : r; break;
        }
    have_bounds:
        if (lo < start) lo = start;
        if (hi > end - 1) hi = end - 1;
        if (lo > end) lo = end;
        if (hi < start - 1) hi = start - 1;
        while (ch < hi) {                       // righe che entrano
            ch++;                               // fuori dalla macro: WARG non valuta l'indice senza argomenti
            if (star) { count++; continue; }
            const SortKey* v = ARG(ch);
            if (v->null) continue;
            count++;
            if (v->is_num) dsum += v->num;
            if (v->is_int) { if (!overflow && __builtin_add_overflow(isum, v->inum, &isum)) overflow = true; }
            else nonint++;
            if (is_min || is_max) {
                while (qt > qh) {
                    int cm = key_cmp(ARG(dq[qt - 1]), v);
                    if (is_min ? cm > 0 : cm < 0) qt--; else break;
                }
                dq[qt++] = ch;
            }
        }
        while (cl < lo) {                       // righe che escono
            if (cl <= ch) {
                const SortKey* v = ARG(cl);
                if (star) count--;
                else if (!v->null) {
                    count--;
                    if (v->is_num) dsum -= v->num;
                    if (v->is_int) { if (!overflow && __builtin_sub_overflow(isum, v->inum, &isum)) overflow = true; }
                    else nonint--;
                    if (qt > qh && dq[qh] == cl) qh++;
                }
            }
            cl++;
        }
        if (ch < cl - 1) ch = cl - 1;           // frame vuoto oltre la riga attuale
        SortKey* o = WOUT(rows, r);
        free(o->str);
        memset(o, 0, sizeof(*o));
        bool empty = lo > hi;
        o->is_dec = false;
        if (!strcmp(f, "COUNT")) { o->is_num = o->is_int = true; o->inum = count; o->num = (double)count; }
        else if (!strcmp(f, "FIRST_VALUE")) { if (empty) o->null = true; else oval_copy(o, ARG(lo)); }
        else if (!strcmp(f, "LAST_VALUE"))  { if (empty) o->null = true; else oval_copy(o, ARG(hi)); }
        else if (count == 0) o->null = true;
        else if (is_min || is_max) oval_copy(o, ARG(dq[qh]));
        else if (!strcmp(f, "SUM") && !nonint && !overflow) { o->is_num = o->is_int = true; o->inum = isum; o->num = (double)isum; }
        else if (!strcmp(f, "SUM")) { o->is_num = true; o->num = dsum; }
        else { o->is_num = true; o->num = dsum / (double)count; }   // AVG
    }
    #undef RV
    #undef KEY
    #undef ARG
}


// Funzioni che guardano tutta la partizione (o un frame): NTILE, LAG / LEAD, FIRST_VALUE,
// LAST_VALUE, NTH_VALUE, PERCENT_RANK, CUME_DIST.
static bool win_part(WinRun* c, const SortKey* rows, int n) {
    if (c->framed) {
        if (n > c->dqcap) {
            int* nd = sv_realloc(c->dq, sizeof(int) * (size_t)n);
            if (!nd) return false;
            c->dq = nd;
            c->dqcap = n;
        }
        window_frame(c, rows, n);
        return true;
    }
    const WindowSpec* ws = c->ws;
    const char* f = c->f;
    int nargs = c->w->nargs, start = 0, end = n;
    EvalCtx* ec = c->ec;
    for (int g = start; g < end; ) {                      // gruppi di pari
        int ge = g + 1;
        while (ge < end && keys_equal(WKEY(rows, g), WKEY(rows, ge), ws->npart, c->K)) ge++;
        for (int r = g; r < ge; r++) {
            SortKey* o = WOUT(rows, r);
            free(o->str);
            memset(o, 0, sizeof(*o));
            if (!strcmp(f, "NTILE")) {
                const SortKey* b = WARG(rows, start, 0);
                int64_t buckets = b->is_num ? (int64_t)b->num : 0;
                if (buckets < 1) { snprintf(ec->err, sizeof(ec->err), "NTILE needs a positive number of groups"); return false; }
                int64_t cnt = end - start, size = cnt / buckets, extra = cnt % buckets, pos = r - start;
                int64_t iv = pos < extra * (size + 1) ? pos / (size + 1) + 1 : extra + (size ? (pos - extra * (size + 1)) / size : 0) + 1;
                o->is_num = o->is_int = true; o->inum = iv; o->num = (double)iv;
            } else if (!strcmp(f, "LAG") || !strcmp(f, "LEAD")) {
                const SortKey* ov = WARG(rows, r, 1);
                int64_t off = nargs > 1 ? (ov->is_num ? (int64_t)ov->num : 0) : 1;
                int64_t t = !strcmp(f, "LAG") ? r - off : r + off;
                if (t >= start && t < end) oval_copy(o, WARG(rows, t, 0));
                else if (nargs > 2) oval_copy(o, WARG(rows, r, 2));
                else o->null = true;
            } else if (!strcmp(f, "FIRST_VALUE")) oval_copy(o, WARG(rows, start, 0));
            else if (!strcmp(f, "PERCENT_RANK")) { o->is_num = true; o->num = end - start > 1 ? (double)(g - start) / (double)(end - start - 1) : 0; }
            else if (!strcmp(f, "CUME_DIST"))    { o->is_num = true; o->num = (double)(ge - start) / (double)(end - start); }
            else if (!strcmp(f, "NTH_VALUE")) {      // n-esima riga della finestra (fino ai pari della riga corrente)
                const SortKey* nv = WARG(rows, r, 1);
                int64_t nth = nv->is_num ? (int64_t)nv->num : 0;
                int last = ws->nord ? ge - 1 : end - 1;
                if (nth < 1) { snprintf(ec->err, sizeof(ec->err), "NTH_VALUE needs a positive row number"); return false; }
                if (start + nth - 1 <= last) oval_copy(o, WARG(rows, start + nth - 1, 0)); else o->null = true;
            }
            else oval_copy(o, WARG(rows, ws->nord ? ge - 1 : end - 1, 0));      // LAST_VALUE
        }
        g = ge;
    }
    return true;
}

// calcola il buffer (gruppo di pari o partizione) e lo svuota
static bool win_flush(WinRun* c) {
    int n = c->buf.nrows;
    if (!n) return true;
    const SortKey* rows = c->buf.v;
    bool ok = true;
    if (c->mode == WM_PEERS) {
        for (int r = 0; r < n; r++) wacc_add(&c->acc, c->f, WARG(rows, r, 0), c->star);
        for (int r = 0; r < n; r++) wacc_result(&c->acc, c->f, WOUT(rows, r));
    } else ok = win_part(c, rows, n);
    arena_reset(&c->buf.sa);
    c->buf.nrows = 0;
    return ok;
}

// una riga ordinata (stride S): letta subito (WM_RANK) o messa nel buffer
static bool win_push(WinRun* c, const SortKey* row) {
    const SortKey* k = row + 1 + c->A;
    int np = c->ws->npart, K = c->K;
    if (c->mode == WM_RANK) {
        bool newpart = !c->have_ref || !keys_equal(c->ref, k, 0, np);
        bool newpeer = newpart || !keys_equal(c->ref, k, np, K);
        if (newpart) c->seen = c->dense = 0;
        if (newpeer) {
            c->gstart = c->seen;
            c->dense++;
            for (int j = 0; j < K; j++) oval_copy(&c->ref[j], &k[j]);
            c->have_ref = true;
        }
        int64_t iv = !strcmp(c->f, "ROW_NUMBER") ? c->seen + 1 : !strcmp(c->f, "RANK") ? c->gstart + 1 : c->dense;
        SortKey* o = &c->vals[row[0].inum];
        free(o->str);
        memset(o, 0, sizeof(*o));
        o->is_num = o->is_int = true; o->inum = iv; o->num = (double)iv;
        c->seen++;
        return true;
    }
    if (c->buf.nrows) {
        const SortKey* b = orow(&c->buf, 0) + 1 + c->A;
        bool newpart = !keys_equal(b, k, 0, np);
        if (newpart || (c->mode == WM_PEERS && !keys_equal(b, k, np, K))) {
            if (!win_flush(c)) return false;
            if (newpart) wacc_reset(&c->acc);
        }
    }
    SortKey* d = orows_add(&c->buf);
    if (!d) return false;
    for (int j = 0; j < c->S; j++) {
        d[j] = row[j];
        if (!row[j].str) continue;
        size_t l = strlen(row[j].str) + 1;
        if (!(d[j].str = arena_alloc(&c->buf.sa, l))) return false;
        memcpy(d[j].str, row[j].str, l);
    }
    return true;
}

#define WIN_BATCH 2048

bool window_compute(SelectPlan* p, ArmState* st, EvalCtx* ec, ASTExpr* w, const int* units, int n, SortKey* vals) {
    if (n <= 0) return true;
    WindowSpec* ws = w->win;
    WinRun run, *c = &run;
    memset(c, 0, sizeof(*c));
    c->ws = ws; c->f = w->func; c->w = w; c->ec = ec; c->vals = vals;
    c->K = ws->npart + ws->nord;
    c->A = w->nargs < 3 ? w->nargs : 3;
    c->S = 1 + c->A + c->K;
    const char* f = w->func;
    c->star = !strcmp(f, "COUNT") && w->nargs == 0;
    c->aggregate = !strcmp(f, "COUNT") || !strcmp(f, "SUM") || !strcmp(f, "AVG") || !strcmp(f, "MIN") || !strcmp(f, "MAX");
    // frame esplicito (ROWS / RANGE BETWEEN ...): aggregati e FIRST_VALUE / LAST_VALUE
    c->framed = ws->frame && (c->aggregate || !strcmp(f, "FIRST_VALUE") || !strcmp(f, "LAST_VALUE"));
    c->mode = !strcmp(f, "ROW_NUMBER") || !strcmp(f, "RANK") || !strcmp(f, "DENSE_RANK") ? WM_RANK
            : c->aggregate && !c->framed ? WM_PEERS : WM_PART;
    c->acc.all_int = true;
    c->buf.ncols = c->S;
    c->buf.sarena = true;
    ORows blk = {0}, in = {0};
    blk.ncols = c->S;
    blk.sarena = true;
    bool* desc = sv_calloc((size_t)(c->K ? c->K : 1), sizeof(bool));
    c->ref = sv_calloc((size_t)(c->K ? c->K : 1), sizeof(SortKey));
    for (int k = ws->npart; desc && k < c->K; k++) desc[k] = ws->desc[k - ws->npart];
    XSort* xs = desc && c->ref ? xsort_new(1 + c->A, c->K, desc, NULL) : NULL;
    bool ok = xs != NULL;
    if (ok) xsort_keep_keys(xs);
    for (int i = 0; ok && i < n; i++) {
        arm_set_unit(p, st, ec, units[i]);
        SortKey* row = orows_add(&blk);
        if (!row) { ok = false; break; }
        row[0].is_num = row[0].is_int = true;
        row[0].inum = units[i];
        row[0].num = (double)units[i];
        for (int a = 0; a < c->A; a++) {
            EvalVal v;
            eval_expr(w->args[a], ec, &v);
            orows_set(&blk, &row[1 + a], &v);
        }
        for (int k = 0; k < c->K; k++) {
            EvalVal v;
            eval_expr(k < ws->npart ? ws->part[k] : ws->ord[k - ws->npart], ec, &v);
            orows_set(&blk, &row[1 + c->A + k], &v);
        }
        if (ec->err[0]) ok = false;
        else if (blk.nrows == WIN_BATCH || i == n - 1) {
            ok = xsort_add(xs, &blk);
            arena_reset(&blk.sa);
            blk.nrows = 0;
        }
    }
    if (ok) ok = xsort_finish(xs);
    while (ok) {
        int got = xsort_next(xs, &in, WIN_BATCH);
        if (got <= 0) { ok = got == 0; break; }
        for (int r = 0; ok && r < in.nrows; r++) ok = win_push(c, orow(&in, r));
        arena_reset(&in.sa);
        in.nrows = 0;
    }
    if (ok) ok = win_flush(c);
    if (!ok && !ec->err[0] && xs) snprintf(ec->err, sizeof(ec->err), "%s", xsort_error(xs));
    xsort_free(xs);
    orows_free(&blk);
    orows_free(&in);
    orows_free(&c->buf);
    for (int k = 0; c->ref && k < c->K; k++) free(c->ref[k].str);
    free(c->ref);
    free(desc);
    free(c->acc.best.str);
    free(c->dq);
    return ok;
}
