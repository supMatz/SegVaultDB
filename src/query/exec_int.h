#ifndef SV_EXEC_INT_H
#define SV_EXEC_INT_H
// Interno al motore delle query (executor.c, eval.c): tipi e funzioni condivisi fra i file dell'esecutore.
// Non fa parte dell'API (quella è executor.h): nessun altro modulo lo include.
#include "common.h"
#include "sv_alloc.h"
#include "sv_strbuf.h"
#include "executor.h"
#include "u8case.h"
#include "../platform_lock.h"
#include "../table/overflow.h"
#include "../table/binesc.h"
#include "sqljson.h"
#include "regex.h"
#include "stats.h"
#include "decimal.h"
#include "../bridge/auth.h"
#include "../bridge/locks.h"
#include "platform_compat.h"
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <stdatomic.h>
#include <math.h>
#include <stdint.h>
#include <strings.h>
#include <limits.h>
#include <errno.h>
// (P4.5) a fine statement: gli avvisi nuovi diventano quelli di SHOW WARNINGS, o si azzerano
void executor_warnings_finish(void);
#ifdef _WIN32
__declspec(dllimport) void __stdcall Sleep(unsigned long ms);
static inline void sv_win_sleep(unsigned long ms) { Sleep(ms); }

#endif

#define SUBK_UDF 100      // EXPR_FUNC con subkind SUBK_UDF: funzione definita dall'utente (CREATE FUNCTION)
typedef struct { int y, mo, d, h, mi, s; long us; bool has_date, has_time; } MyDT;   // data e ora di MySQL (eval.c)
typedef SvStrBuf TextBuf;

// nome della funzione SQL f (lunghezza flen) uguale al letterale lit? Prima la lunghezza (costante) e il primo
// carattere, poi memcmp (CR-M2)
#define FIS(lit) (flen == sizeof(lit) - 1 && f[0] == (lit)[0] && !memcmp(f, (lit), sizeof(lit) - 1))

#define KEY_INLINE_MAX 200
#define KEY_BUF        4096     // chiave di 16 colonne (SV_MAX_KEY_COLS) da KEY_INLINE_MAX + separatore ciascuna

#define EV_STR_MAX 511   // come Cell.value: un testo più lungo non entrerebbe nel risultato

typedef struct {
    bool        null;
    bool        is_num;
    bool        is_int;
    int64_t     inum;      // valore intero esatto (se is_int)
    double      num;
    const char* str;       // testo (stringhe e numeri formattati); punta a buf o a memoria della tupla
    bool        ci;        // testo di una colonna con collation _ci: confronti senza maiuscole (MySQL)
    bool        is_dec;    // decimale esatto (P1.9): str = il testo esatto, num = l'approssimazione double
    bool        is_unsigned; // intero senza segno (CAST ... AS UNSIGNED, colonna UNSIGNED): l'aritmetica intera
                             // resta senza segno e un risultato negativo è un errore come in MySQL (CR-B10)
    char        buf[EV_STR_MAX + 1];
} EvalVal;

// set di caratteri di una tabella, ricavato dalla sua collation (latin1_swedish_ci -> latin1; senza: utf8mb4)
static inline void tab_charset(const TableSchema* ts, char* out, size_t n) {
    const char* c = ts->collation[0] ? ts->collation : "utf8mb4_bin";
    size_t k = strcspn(c, "_");
    if (k >= n) k = n - 1;
    memcpy(out, c, k);
    out[k] = '\0';
}
// collation effettiva di una colonna di testo, nel set di caratteri della tabella: la COLLATE della colonna
// (COLF_CI / COLF_BIN) diventa <charset>_general_ci (latin1_swedish_ci) o <charset>_bin
static inline const char* col_collation(const TableSchema* ts, const Column* col, char* out, size_t n) {
    size_t l = strlen(ts->collation);
    bool tci = l > 3 && !strcmp(ts->collation + l - 3, "_ci");
    const char* tc = ts->collation[0] ? ts->collation : "utf8mb4_bin";
    bool want_ci = (col->flags & COLF_CI) ? true : (col->flags & COLF_BIN) ? false : tci;
    if (want_ci == tci) return tc;
    char cs[32];
    tab_charset(ts, cs, sizeof(cs));
    if (!strcmp(cs, "binary")) snprintf(cs, sizeof(cs), "utf8mb4");
    if (!want_ci) snprintf(out, n, "%s_bin", cs);
    else if (!strcmp(cs, "latin1")) snprintf(out, n, "latin1_swedish_ci");
    else snprintf(out, n, "%s_general_ci", cs);
    return out;
}
// valore tipizzato conservato (risultati, chiavi di ordinamento, funzioni finestra)
typedef struct SortKey { bool null, is_num, is_int, ci, is_dec, is_unsigned; int64_t inum; double num; char* str; } SortKey;

// colonna di testo di una tabella con collation *_ci (creata da un'applicazione MySQL): i confronti,
// gli indici, GROUP BY e ORDER BY ignorano maiuscole e minuscole, come in MySQL
static inline bool col_is_ci(const TableSchema* ts, int c) {
    if (!ts || c < 0 || c >= ts->num_columns) return false;
    DataType t = ts->columns[c].type;
    if (t != SV_TYPE_VARCHAR && t != SV_TYPE_CHAR && t != SV_TYPE_TEXT) return false;
    if (ts->columns[c].flags & COLF_BIN) return false;          // COLLATE sulla colonna: prevale sulla tabella
    if (ts->columns[c].flags & COLF_CI) return true;
    size_t l = strlen(ts->collation);
    return l > 3 && !strcmp(ts->collation + l - 3, "_ci");
}

// confronto di testi senza maiuscole, anche per lettere accentate, greche e cirilliche (u8case.h)
static inline int ci_cmp(const char* a, const char* b) { return u8_ci_cmp(a, b); }

// copia in minuscolo (malloc); NULL se manca memoria
static inline char* ci_fold(const char* s) {
    size_t l = strlen(s);
    char* o = sv_malloc(l + 1);
    if (!o) return NULL;
    u8_ci_fold(o, s);                                   // senza maiuscole e senza accenti (collation _ci)
    return o;
}

static inline void ev_null(EvalVal* v) { v->null = true; v->is_num = v->is_int = false; v->str = ""; v->ci = false; v->is_dec = false; v->is_unsigned = false; }

// i numeri vengono convertiti in testo solo quando serve (ev_s): confronti, aritmetica e
// filtri lavorano sui valori binari, senza snprintf per ogni riga
static inline void ev_int(EvalVal* v, int64_t x) {
    v->null = false; v->is_num = v->is_int = true; v->inum = x; v->num = (double)x; v->str = NULL; v->ci = false; v->is_dec = false; v->is_unsigned = false;
}

static inline void ev_num(EvalVal* v, double x) {
    if (x != x || x - x != 0) { ev_null(v); return; }        // NaN / infinito: NULL
    v->null = false; v->is_num = true; v->is_int = false; v->num = x; v->str = NULL; v->ci = false; v->is_dec = false; v->is_unsigned = false;
}

// decimale esatto (P1.9): text deve restare valido finché si usa il valore (letterale dell'albero, colonna
// della tupla) oppure copy = true (risultato calcolato: nel buffer). Testo che non è un decimale: come numero
static inline void ev_dec_text(EvalVal* v, const char* text, bool copy) {
    Dec d;
    if (!dec_parse(text, &d)) { v->null = false; v->is_int = false; v->is_dec = false; v->ci = false; v->is_unsigned = false;
                                v->is_num = true; v->num = strtod(text, NULL); v->str = NULL; return; }
    v->null = false; v->is_num = true; v->is_int = false; v->is_dec = true; v->ci = false; v->is_unsigned = false;
    v->num = dec_to_double(&d);
    if (copy) { snprintf(v->buf, sizeof(v->buf), "%s", text); v->str = v->buf; }
    else v->str = text;
}

static inline void ev_dec(EvalVal* v, const Dec* d) {
    v->null = false; v->is_num = true; v->is_int = false; v->is_dec = true; v->ci = false; v->is_unsigned = false;
    dec_format(d, v->buf, sizeof(v->buf));
    v->str = v->buf;
    v->num = dec_to_double(d);
}

// il valore come decimale esatto: un decimale o un intero (non un double né un testo)
static inline bool ev_get_dec(const EvalVal* v, Dec* d) {
    if (v->null || !v->is_num) return false;
    if (v->is_int) { dec_from_i64(v->inum, d); return true; }
    return v->is_dec && v->str && dec_parse(v->str, d);
}

// aritmetica decimale: almeno un decimale e l'altro decimale o intero (con un double si resta nel double, come MySQL)
static inline bool ev_dec_pair(const EvalVal* a, const EvalVal* b, Dec* x, Dec* y) {
    if (!(a->is_dec || b->is_dec)) return false;
    return ev_get_dec(a, x) && ev_get_dec(b, y);
}

// testo del valore ("" per NULL); per i numeri viene formattato alla prima richiesta
static inline const char* ev_s(const EvalVal* cv) {
    EvalVal* v = (EvalVal*)cv;
    if (v->null) return "";
    if (v->str) return v->str;
    if (v->is_int) {                       // ogni intero di ogni riga del risultato passa di qui: senza snprintf
        char t[24];
        int k = (int)sizeof(t);
        unsigned long long u = v->inum < 0 ? 0ULL - (unsigned long long)v->inum : (unsigned long long)v->inum;
        do { t[--k] = (char)('0' + u % 10); u /= 10; } while (u);
        if (v->inum < 0) t[--k] = '-';
        memcpy(v->buf, t + k, sizeof(t) - (size_t)k);
        v->buf[sizeof(t) - (size_t)k] = '\0';
    } else snprintf(v->buf, sizeof(v->buf), "%.15g", v->num);
    v->str = v->buf;
    return v->str;
}

// testo: copia nel buffer (false se più lungo di EV_STR_MAX)
static inline bool ev_text(EvalVal* v, const char* s, size_t n) {
    v->null = false; v->is_num = v->is_int = false; v->is_dec = false; v->is_unsigned = false;
    if (n > EV_STR_MAX) return false;
    memcpy(v->buf, s, n);
    v->buf[n] = '\0';
    v->str = v->buf;
    return true;
}

// copia sicura (il puntatore str può riferirsi al buffer interno)
static inline void ev_copy(EvalVal* dst, const EvalVal* src) {
    bool own = src->str == src->buf;
    *dst = *src;
    if (own) dst->str = dst->buf;
}

// testo numerico per intero? ("12", " -3 ") -> valore
static inline bool text_is_number(const char* s, double* out) {
    char* end = NULL;
    while (isspace((unsigned char)*s)) s++;
    if (!*s) return false;
    double d = strtod(s, &end);
    if (end == s) return false;
    while (isspace((unsigned char)*end)) end++;
    if (*end) return false;
    *out = d;
    return true;
}

// valore numerico di qualunque cosa (testo: prefisso numerico come MySQL, altrimenti 0)
static inline double ev_as_num(const EvalVal* v) {
    if (v->is_num) return v->num;
    return strtod(ev_s(v), NULL);
}

// confronto: numeri fra loro, numero contro testo numerico, altrimenti testo
static inline int ev_cmp(const EvalVal* a, const EvalVal* b) {
    if (a->is_num && b->is_num) {
        if (a->is_int && b->is_int) return a->inum < b->inum ? -1 : a->inum > b->inum;
        Dec x, y;
        if (ev_dec_pair(a, b, &x, &y)) return dec_cmp(&x, &y);       // 0.10 + 0.20 = 0.30: esatto
        return a->num < b->num ? -1 : a->num > b->num;
    }
    if (a->is_num || b->is_num) {
        double d;
        const EvalVal* txt = a->is_num ? b : a;
        if (text_is_number(ev_s(txt), &d)) {
            double x = a->is_num ? a->num : d, y = a->is_num ? d : b->num;
            return x < y ? -1 : x > y;
        }
    }
    int c = (a->ci || b->ci) ? ci_cmp(ev_s(a), ev_s(b)) : strcmp(ev_s(a), ev_s(b));
    return c < 0 ? -1 : c > 0;
}

// -1 = NULL (sconosciuto), 0 = falso, 1 = vero
static inline int ev_truth(const EvalVal* v) {
    if (v->null) return -1;
    return ev_as_num(v) != 0 ? 1 : 0;
}

static inline void ev_from_value(EvalVal* out, const Value* v, DataType type);

static inline bool is_num_storage(DataType t) { return t == SV_TYPE_INT || t == SV_TYPE_BIGINT || t == SV_TYPE_FLOAT || t == SV_TYPE_BOOL; }

// valore di una colonna con le sue opzioni: BIGINT UNSIGNED oltre 2^63 (bit negativi) è il suo valore esatto
static inline void ev_from_col(EvalVal* out, const Value* v, const Column* col) {
    if (col->type == SV_TYPE_BIGINT && (col->flags & COLF_UNSIGNED) && !v->is_null && v->bigint_val < 0) {
        Dec d;
        dec_from_u64((uint64_t)v->bigint_val, &d);
        ev_dec(out, &d);
        out->is_unsigned = true;
        return;
    }
    ev_from_value(out, v, col->type);
    if ((col->flags & COLF_UNSIGNED) && !out->null && (col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT))
        out->is_unsigned = true;
}

// operando intero per l'aritmetica UNSIGNED: un intero con segno (is_int) o un valore unsigned, anche oltre 2^63
// (salvato come decimale esatto). Un DECIMAL con virgola, un double o un testo non lo sono (CR-B10)
static inline bool ev_int_operand(const EvalVal* v) { return v->is_int || v->is_unsigned; }

// valore di una colonna della tupla
static inline void ev_from_value(EvalVal* out, const Value* v, DataType type) {
    out->ci = false;
    if (v->is_null) { ev_null(out); return; }
    switch (type) {
        case SV_TYPE_INT:    ev_int(out, v->int_val); return;
        case SV_TYPE_BIGINT: ev_int(out, v->bigint_val); return;
        case SV_TYPE_BOOL:   ev_int(out, v->bool_val ? 1 : 0); return;
        case SV_TYPE_FLOAT:  ev_num(out, v->float_val); return;
        case SV_TYPE_DECIMAL: {   // salvato come testo: decimale esatto (testi di versioni precedenti: come numero)
            out->null = false;
            out->str = v->str_val ? v->str_val : "";
            out->is_unsigned = false;
            Dec dd;
            if (dec_parse(out->str, &dd)) { out->is_dec = true; out->is_num = true; out->is_int = false; out->num = dec_to_double(&dd); return; }
            double d;
            out->is_int = false;
            out->is_dec = false;
            out->is_num = text_is_number(out->str, &d);
            out->num = out->is_num ? d : 0;
            return;
        }
        default:
            out->null = false; out->is_num = out->is_int = false; out->is_dec = false; out->is_unsigned = false;
            out->str = v->str_val ? v->str_val : "";
            return;
    }
}


// ═════════════════════════════════════════════════════════════════
//  Mappa testo -> intero (indici, gruppi, DISTINCT)
// ═════════════════════════════════════════════════════════════════

typedef struct { char* key; int val; } SMSlot;
// borrowed: le chiavi appartengono a chi usa la mappa (indici in memoria: il testo nell'arena dell'indice)
typedef struct { SMSlot* s; size_t cap, n; bool borrowed; } StrMap;

static inline uint64_t hash_bytes(const char* k) {
    uint64_t h = 1469598103934665603ULL;          // FNV-1a
    for (; *k; k++) { h ^= (unsigned char)*k; h *= 1099511628211ULL; }
    return h;
}

static inline void sm_free(StrMap* m) {
    for (size_t i = 0; !m->borrowed && i < m->cap; i++) free(m->s[i].key);
    free(m->s);
    m->s = NULL; m->cap = m->n = 0;
}

static inline bool sm_grow(StrMap* m) {
    size_t nc = m->cap ? m->cap * 2 : 64;
    SMSlot* ns = sv_calloc(nc, sizeof(SMSlot));
    if (!ns) return false;
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->s[i].key) continue;
        size_t j = hash_bytes(m->s[i].key) & (nc - 1);
        while (ns[j].key) j = (j + 1) & (nc - 1);
        ns[j] = m->s[i];
    }
    free(m->s);
    m->s = ns;
    m->cap = nc;
    return true;
}

// slot della chiave; con create la inserisce (val = -1) se manca. NULL se manca memoria.
static inline SMSlot* sm_slot(StrMap* m, const char* key, bool create) {
    if (create && (m->n + 1) * 10 >= m->cap * 7 && !sm_grow(m)) return NULL;
    if (!m->cap) return NULL;
    size_t j = hash_bytes(key) & (m->cap - 1);
    while (m->s[j].key) {
        if (strcmp(m->s[j].key, key) == 0) return &m->s[j];
        j = (j + 1) & (m->cap - 1);
    }
    if (!create) return NULL;
    m->s[j].key = m->borrowed ? (char*)key : sv_strdup(key);    // borrowed: chi chiama mette il testo suo
    if (!m->s[j].key) return NULL;
    m->s[j].val = -1;
    m->n++;
    return &m->s[j];
}


#define MAX_SOURCES 61           // FROM + 60 JOIN, come MySQL (maschere delle sorgenti a 64 bit)
// colonna legata (ASTExpr.bound): sorgente s e colonna c codificate come s * BOUND_STRIDE + c + 1 (0 = non legata,
// negativo = alias della SELECT). Prima il passo era il letterale 1024, uguale per coincidenza a SV_MAX_COLUMNS (CR-B3)
#define BOUND_STRIDE      SV_MAX_COLUMNS
#define BOUND_MAKE(s, c)  ((s) * BOUND_STRIDE + (c) + 1)
#define BOUND_SRC(b)      (((b) - 1) / BOUND_STRIDE)
#define BOUND_COL(b)      (((b) - 1) % BOUND_STRIDE)
_Static_assert((long long)(MAX_SOURCES + 64) * BOUND_STRIDE < 2147483647LL, "ASTExpr.bound: sorgenti x colonne oltre un int");

// arena: righe lette da una tabella allocate a blocchi e liberate tutte insieme
typedef struct ArenaBlk { struct ArenaBlk* next; size_t used, cap; } ArenaBlk;
typedef struct { ArenaBlk* head; } Arena;

static inline void* arena_alloc(Arena* a, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (!a->head || a->head->used + n > a->head->cap) {
        // blocchi che raddoppiano da 1 KB a 64 KB: una SELECT di una riga non chiede (e libera) 64 KB a ogni query (R6)
        size_t step = a->head ? (a->head->cap + sizeof(ArenaBlk)) * 2 : 1024;
        if (step > 65536) step = 65536;
        size_t cap = n > step - sizeof(ArenaBlk) ? n : step - sizeof(ArenaBlk);
        ArenaBlk* b = sv_malloc(sizeof(ArenaBlk) + cap);
        if (!b) return NULL;
        b->next = a->head; b->used = 0; b->cap = cap;
        a->head = b;
    }
    void* p = (char*)(a->head + 1) + a->head->used;
    a->head->used += n;
    return p;
}

static inline void arena_free(Arena* a) {
    while (a->head) { ArenaBlk* n = a->head->next; free(a->head); a->head = n; }
}

// svuota l'arena tenendo il blocco più recente, riusato dalle allocazioni successive
static inline void arena_reset(Arena* a) {
    if (!a->head) return;
    for (ArenaBlk* b = a->head->next; b; ) { ArenaBlk* n = b->next; free(b); b = n; }
    a->head->next = NULL;
    a->head->used = 0;
}

typedef struct {
    char         name[SV_MAX_NAME_LEN];    // nome con cui la si qualifica (alias o nome)
    char         table[SV_MAX_NAME_LEN];   // nome reale
    TableSchema* ts;                       // schema (vista: schema costruito dal risultato)
    TableSchema* own_ts;                   // da liberare (viste)
    Tuple**      rows;
    RID*         rids;
    int          n;
    bool         is_view;
    bool         loaded;
    bool         arena_rows;               // righe nell'arena (non si liberano una per una)
    Arena        arena;
    char         db[SV_MAX_NAME_LEN];      // database della tabella ("" = il corrente)
    // sorgente laterale (LATERAL (subquery), JSON_TABLE, GENERATE_SERIES): righe ricalcolate per ogni
    // combinazione delle sorgenti a sinistra, tenute in pool fino alla prossima esecuzione del piano
    bool         lateral;
    struct SelectPlan* lat_plan;
    struct BindCtx* lat_bind;
    const struct TableFunc* tf;
    bool         lat_typed;                // tipi delle colonne della subquery già decisi dai valori
    Tuple**      pool;
    int          npool, cappool;
    // riferimenti alle colonne nella query (P1.14), contati dal binder (255 = molti, non si scende più): la scansione
    // copia nell'arena solo i testi delle colonne che servono dopo i filtri di lettura
    uint8_t      needc[SV_MAX_COLUMNS];
    const char*  chkdb;                    // P4.29: database (del catalogo) se SELECT è dato solo su colonne; NULL = tabella intera
    // lettura a blocchi (P1.14, risultati in streaming): la scansione resta aperta fra un blocco e l'altro
    HeapScan*    bscan;
    HeapFile*    bhf;
    bool         bmore;                    // la scansione non è finita: c'è un altro blocco
    ASTExpr*  rcond[2];         // condizioni inclusive (>=, <=) che hanno dato gli estremi dell'intervallo (find_range)
    void*     fview;            // ExprVec*: filtri di lettura da usare al posto di pre_static (NULL = quelli)
    const void* fast;           // FastPreds* (select.c) durante una scansione completa: filtri sui byte della riga
    void*     topg;             // TopGate* (select.c) durante una scansione con ORDER BY ... LIMIT senza indice (P1.14)
    struct DirectOut* direct;   // C2: le righe lette vanno nel risultato, non in rows (select_stream.c)
} Source;

static inline void src_need(Source* S, int c) { if (S && c >= 0 && c < SV_MAX_COLUMNS && S->needc[c] < 255) S->needc[c]++; }

typedef struct SelectPlan SelectPlan;

typedef struct EvalCtx {
    Source*   src;
    int       nsrc;
    Tuple**   cur;              // riga corrente di ogni sorgente (NULL = riga mancante di un outer join)
    Tuple***  grp;              // righe del gruppo corrente (aggregati); NULL fuori dai gruppi
    int       ngrp;
    ASTExpr** sel;              // espressioni della SELECT (alias in HAVING / ORDER BY)
    int       nsel;
    char      err[256];         // primo errore di valutazione
    ExecCtx*  x;                // per eseguire le subquery
    struct EvalCtx* outer;      // query esterna (colonne correlate)
    struct SortKey** win;       // valori delle funzioni finestra (per funzione, per unità)
    int       win_row;          // unità corrente (combinazione o gruppo)
    const struct GroupAggs* gaggs;   // aggregati calcolati durante la scansione (P1.14), per gruppo = win_row
    bool      may_yield;        // fra una riga e l'altra si può cedere il motore (SelectPlan.may_yield)
} EvalCtx;

// funzioni di MySQL con argomenti già valutati (eval_mysql.c): tabella nome -> funzione; eval NULL = nella catena di
// eval_mysql_vals (eval.c). a = valori degli argomenti, na = e->nargs
typedef bool (*MyFuncEval)(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
typedef struct { const char* name; MyFuncEval eval; } MyFuncDef;
extern const MyFuncDef g_my_funcs[];
uint64_t db_schema_generation(void);               // cambia dopo ogni DDL (src/bridge/db_api.c)
bool  sql_mode_strict(void);                       // la sessione è in una modalità strict? (P4.5)
void  sql_mode_set(const char* v);                 // SET sql_mode (NULL = DEFAULT)
char* coerce_value(const Column* c, const char* v, int* warn);   // valore corretto come MySQL senza strict (malloc), NULL = nessuno; *warn = codice d'avviso o 0
extern const int g_my_nfuncs;
// funzioni spaziali (eval_geo.c)
bool geo_from_text(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_from_wkb(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_point(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_as(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_xy(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_srid(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_type(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_distance(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_distance_sphere(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
int vec_parse(const char* s, float* out, int cap);
int vec_column_dim(const Column* c);
bool vec_fromtext(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool vec_tostring(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool vec_dim(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool vec_distance_euclidean(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool vec_distance_cosine(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool vec_distance(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_blob_mbr(const char* s, size_t l, double m[4], uint32_t* srid);
bool geo_mbr_rel(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_contains(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);
bool geo_measure(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na);

#define NL_NONE (-2)                                  // g_nl_preset: nessuna impostazione

static inline void ctx_error(EvalCtx* c, const char* fmt, const char* a) {
    if (c->err[0]) return;
    snprintf(c->err, sizeof(c->err), fmt, a);
}

// risultato DOUBLE: un infinito è l'errore di MySQL "DOUBLE value is out of range" (CR-B10; prima NULL senza errore),
// NaN resta NULL (SQRT(-1), come MySQL)
static inline void ev_num_range(EvalCtx* c, EvalVal* v, double x, const char* what) {
    if (x == x && x - x != 0) { ctx_error(c, "DOUBLE value is out of range in '%s'", what); ev_null(v); return; }
    ev_num(v, x);
}

// ── binding: risolve le colonne e controlla funzioni e aggregati prima di eseguire ──

typedef enum { BIND_ROW, BIND_AGG_OK } BindMode;   // BIND_AGG_OK: SELECT, HAVING, ORDER BY

// nomi definiti con WITH visibili in una query (catena verso le query che la contengono)
typedef struct CteScope { ASTCte* ctes; int n; const struct CteScope* parent; } CteScope;

typedef struct BindCtx {
    Source*   src;
    int       nsrc;             // sorgenti visibili (le condizioni ON vedono solo quelle già unite)
    ASTExpr** sel;              // alias utilizzabili (HAVING / ORDER BY / GROUP BY)
    int       nsel;
    BindMode  mode;
    bool      in_agg;
    bool      saw_agg;
    const char* clause;
    char      err[256];
    ExecCtx*  x;                // NULL: subquery non ammesse
    struct BindCtx* outer;      // query esterna (per le subquery correlate)
    bool      rt_scope;         // ambiente di una routine / trigger: i suoi valori non cambiano durante una query
    SelectPlan* plan;           // piano della query che si sta risolvendo
    int       depth;            // annidamento di viste e subquery
    const CteScope* ctes;
} BindCtx;

// ── sequenze (eval.c) ──
typedef struct {
    char db[SV_MAX_NAME_LEN], name[SV_MAX_NAME_LEN]; int64_t value, inc, minv, maxv, start; bool cycle, called;
    // riserva (P3.9): NEXTVAL salva "res" (fino a 32 incrementi avanti) e poi dà i valori fino a lì senza scrivere il
    // file; dopo una caduta si riparte da res, quindi nessun valore già dato si ripete (resta un salto, come la
    // cache delle sequenze di PostgreSQL). Alla chiusura pulita si salva il valore esatto
    int64_t res; bool has_res;
} Seq;
extern Seq* g_seq;
extern int  g_nseq;
extern const char* const SYSVARS[][2];   // variabili di sistema (@@x), in fondo { NULL, NULL }

// ── accumulatori degli aggregati (eval.c) ──
enum { AGG_OTHER, AGG_COUNT, AGG_SUM, AGG_AVG, AGG_MIN, AGG_MAX, AGG_GCONCAT, AGG_STAT, AGG_BIT, AGG_BOOL, AGG_JSON };
typedef struct {
    int64_t count, isum;
    double  sum;
    bool    all_int, overflow, have_best, any_dec, dec_ok;
    int     max_scale, kind;
    Dec     dsum;                                 // somma esatta se i valori sono decimali e interi (P1.9)
    bool    dfold;                                // dsum contiene già gli interi (finché sono tutti interi bastano isum)
    EvalVal best;
    StrMap* seen;                                 // agg(DISTINCT ...): valori già contati (P1.14, malloc'd)
    TextBuf gc;                                   // GROUP_CONCAT, JSON_*AGG: testo finora, o il risultato finale (P1.14)
    bool    gc_any, gc_full;
    struct GcHeap* gch;                           // GROUP_CONCAT ... ORDER BY: pezzi in attesa (malloc'd)
    double  mean, m2;                             // STD / VAR: Welford, media e somma dei quadrati degli scarti
    uint64_t bits;                                // BIT_AND / OR / XOR
    int     truth;                                // BOOL_AND / OR, EVERY: -1 = nessun valore
    char    op;                                   // BIT_ e BOOL_: 'A' (AND, EVERY), 'O' (OR), 'X' (XOR)
} AggAcc;
#define GAGG_BLOCK 256
struct GroupAggs {
    int      nagg, ngroups, nblocks, capblocks;
    ASTExpr* agg[64];
    AggAcc** blocks;                      // blocchi di GAGG_BLOCK gruppi x nagg accumulatori
};
static inline AggAcc* gagg_acc(const struct GroupAggs* g, int group, int k) {
    return &g->blocks[group / GAGG_BLOCK][(size_t)(group % GAGG_BLOCK) * (size_t)g->nagg + (size_t)k];
}

void agg_acc_init(AggAcc* a, const ASTExpr* e);
bool agg_acc_step(AggAcc* a, EvalVal* v, EvalCtx* c);
bool agg_acc_row(AggAcc* a, ASTExpr* e, EvalCtx* c);
void agg_acc_free(AggAcc* a);
bool agg_streamable(const ASTExpr* e);
int agg_kind(const char* f);
QueryResult* bad_name_error(const char* what);
bool decimal_round(const char* in, int scale, char* out, size_t n);
void ev_set_text(EvalCtx* c, EvalVal* out, const char* s, size_t n);
bool ev_text_long(EvalVal* out, const char* s, size_t n);
bool eval_cond(ASTExpr* e, EvalCtx* c);
void eval_expr(ASTExpr* e, EvalCtx* c, EvalVal* out);
void eval_ft_release(void);                   // cache di MATCH ... AGAINST del thread (fine statement)
QueryResult* exec_sequence(ExecCtx* ctx, ASTNode* n);
bool key_text(char* buf, size_t cap, const char* s);
bool like_match_cs(const char* s, const char* p, char esc, bool cs);
bool mydt_parse(const char* s, MyDT* t);
QueryResult* result_error_msg(const char* msg);
QueryResult* result_ok_msg(int affected);
Tuple* rt_scope_row(void* routine, int s, const TableSchema** ts);
void sql_ident(TextBuf* tb, const char* name);
void sql_lit(TextBuf* tb, const char* v);
void sql_literal(TextBuf* tb, const Cell* c);
const char* sql_mode_value(void);
void tb_put(TextBuf* t, const char* s, size_t n);
int utf8_len(const char* s);
extern _Thread_local bool g_describe;
extern _Thread_local long long g_found_rows;
extern _Thread_local int64_t g_last_insert_id;
extern _Thread_local long long g_row_count;
extern _Thread_local int   g_run_depth;
extern _Thread_local long long g_select_total;
// arena dei testi lunghi dello statement (eval.c). Per funzione e non extern _Thread_local: UBSan di GCC 16 vede
// l'indirizzo di una struttura thread-local di un altro file come nullo (falso positivo riprodotto in 10 righe)
Arena* text_arena(void);

void eval_subquery(ASTExpr* e, EvalCtx* c, EvalVal* out);
void ev_from_oval(EvalVal* v, const SortKey* o);
void rt_eval_function(ASTExpr* e, EvalCtx* c, EvalVal* out);
void temporal_literal(const ASTExpr* col, ASTExpr* lit, BindCtx* b);
void temporal_operand(ASTExpr* cmp, BindCtx* b);
void uservar_set(const char* name, const EvalVal* v);
// ── modifiche di uno statement, calcolate e controllate prima di scriverle (executor.c, routine.c) ──
typedef struct {
    TableSchema* ts;
    RID          rid;
    Tuple*       old;      // riga attuale (immagine per il WAL e gli indici)
    Tuple*       nt;       // nuova riga; NULL = cancellazione
    bool         owns_old;
    bool         direct;   // chiesta dallo statement (non a cascata)
} Change;

typedef struct {
    Change*   v;
    int       n, cap;
    StrMap    idx;         // "tabella:pagina:slot" -> posizione
    ExecCtx*  x;
    Database* db;
} ChangeSet;

// ── ambiente di un trigger o di una routine (routine.c) ──
#define MAX_TRIGGER_DEPTH 16
#define RT_MAX_HANDLERS   32
#define RT_NOT_FOUND      "No data - zero rows fetched, selected, or processed"

enum { CTL_NONE, CTL_LEAVE, CTL_ITERATE, CTL_RETURN, CTL_EXIT };

typedef struct { char name[SV_MAX_NAME_LEN]; ASTNode* sql; QueryResult* res; int pos; bool open; } RtCursor;
typedef struct { TrigStmt* h; int level; } RtHandler;

// Ambiente di un trigger o di una routine. Le variabili locali (parametri e DECLARE) sono le colonne
// di una riga virtuale (sorgente senza nome): le espressioni e le query del corpo le vedono come
// NEW / OLD, con i tipi dichiarati.
typedef struct TrigScope {
    Source  src[3];       // NEW, OLD, variabili
    Tuple*  cur[3];
    BindCtx b;
    EvalCtx e;
    bool    proc;         // corpo di una procedura: tiene l'ultimo risultato e controlla i permessi
    bool    is_function;  // funzione: niente risultati, RETURN obbligatorio
    QueryResult* last;    // ultimo risultato con colonne (SELECT) della procedura
    int     affected;
    TableSchema* vts;     // variabili
    Tuple*  vrow;
    RtCursor* curs;
    int     ncurs;
    RtHandler hs[RT_MAX_HANDLERS];
    int     nh;
    int     level;        // profondità dei blocchi BEGIN ... END
    int     ctl;          // CTL_*: LEAVE / ITERATE / RETURN / uscita da un handler EXIT
    char    ctl_label[SV_MAX_NAME_LEN];
    int     exit_level;
    EvalVal ret;
    bool    has_ret;
    char    last_err[300];  // per RESIGNAL dentro un handler
} TrigScope;

void bind_expr(ASTExpr* e, BindCtx* b);
const char* check_value(const Column* c, const char* v, char* msg, size_t n);
void column_set_from_text(Value* v, const Column* c, const char* text);
QueryResult* exec_call(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_event(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_create_procedure(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_create_trigger(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_drop_procedure(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_drop_table(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_drop_trigger(ExecCtx* ctx, ASTNode* n);
RoutineSchema* find_procedure(Database* db, const char* name);
const char* fire_cascaded(ExecCtx* ctx, Database* db, ChangeSet* cs, bool before, char* msg, size_t mn);
const char* fire_triggers(ExecCtx* ctx, Database* db, TableSchema* ts, const char* event, bool before, bool row, Tuple* oldt, Tuple* newt, const int* set_ci, int nset, char* msg, size_t mn);
bool known_type(const char* t);
void mi_key(const Value* v, DataType t, char* buf, size_t n, bool ci);
DataType parse_type(const char* type_name);
bool rt_is_temp(const char* db, const char* table);
bool rt_set_var(TrigScope* sc, const char* name, const EvalVal* v);
void rt_temp_created(const char* db, const char* table);

// ── indici in memoria (executor.c) ──
typedef struct {
    RID*    r;
    int     n, cap;
    // RID in ordine crescente della chiave primaria intera (pkcol dell'indice): vero solo se ogni RID è entrato in
    // coda con una chiave più alta della precedente (le tabelle AUTO_INCREMENT); ogni altra modifica lo spegne.
    // WHERE indicizzata = v ORDER BY pk LIMIT n legge allora le prime n righe invece di tutte (rids_rows_top)
    bool    pk_sorted;
    bool    inl;            // r sta nell'arena dell'indice (un RID solo): non si libera né si rialloca
    int64_t last_pk;
} RidList;

// arena di un indice in memoria: testi delle chiavi e liste di un RID, liberati tutti insieme. Una chiave di 8 byte
// con strdup costava 32 byte, e un RID con malloc altri 32: 5 milioni di chiavi uniche, ~320 MB solo per quelli
typedef struct KBlk { struct KBlk* next; size_t used, cap; } KBlk;
typedef struct { KBlk* head; size_t bytes; } KArena;
static inline void* karena_alloc(KArena* a, size_t n, size_t align) {
    size_t off = a->head ? (a->head->used + align - 1) & ~(align - 1) : 0;
    if (!a->head || off + n > a->head->cap) {
        size_t cap = n > 65536 - sizeof(KBlk) ? n : 65536 - sizeof(KBlk);
        KBlk* b = sv_try_malloc(sizeof(KBlk) + cap);
        if (!b) return NULL;
        b->next = a->head; b->used = 0; b->cap = cap;
        a->head = b;
        a->bytes += sizeof(KBlk) + cap;
        off = 0;
    }
    void* p = (char*)(a->head + 1) + off;
    a->head->used = off + n;
    return p;
}
static inline void karena_free(KArena* a) {
    while (a->head) { KBlk* n = a->head->next; free(a->head); a->head = n; }
    a->bytes = 0;
}

typedef struct MemIndex {
    int       cols[SV_MAX_KEY_COLS];      // posizioni delle colonne della chiave
    int       ncols;
    StrMap    map;          // chiave -> posizione in lists (testi in arena, come lkeys)
    KArena    arena;
    RidList*  lists;
    int       nlists, caplists;
    bool      has_max;      // massimo intero (AUTO_INCREMENT)
    int64_t   max_int;
    // vista ordinata delle chiavi (scansioni per intervallo): costruita al primo uso,
    // da rifare solo quando compare una chiave nuova
    char**    lkeys;        // testo della chiave di ogni lista
    int*      ord;          // liste in ordine di chiave
    int64_t*  okey;         // chiave numerica di ogni lista (colonne intere)
    int       nord;
    bool      ord_ok;
    bool      has_long;     // qualche chiave è in forma lunga: niente scansioni per intervallo (l'ordine non vale)
    // indice pigro (P1.15): base_root != 0 = le chiavi non in map stanno nell'albero su disco base_root (scritto
    // all'ultimo checkpoint); in map ci sono solo le chiavi lette o cambiate da allora, con la lista intera dei RID
    // (una lista vuota nasconde la chiave della base). Niente lettura della tabella per costruirlo
    uint32_t  base_root;
    uint8_t   base_fl;      // forma delle chiavi della base: tree_ci del descrittore dell'albero (TREE_ORD, TREE_DUPS, TREE_TXT, piegatura)
    BufferPool* bp;
    int       pkcol;        // colonna della chiave primaria intera di una colonna sola (-1: nessuna; vedi RidList)
    long      nrids;        // RID nelle liste (stima della memoria senza scorrerle: executor_index_bytes)
    uint64_t  built_seq;    // sequenza delle modifiche (db_api) quando è stato costruito: un ROLLBACK che annulla
                            // modifiche più recenti lo scarta (le sue chiavi le includono senza diario)
    struct MemIndex* next;
    // i nomi in fondo (3,5 KB dal P3.12): i campi letti a ogni statement (executor_index_bytes) restano vicini
    char      db[SV_MAX_NAME_LEN], table[SV_MAX_NAME_LEN];
    char      col[SV_MAX_NAME_LEN * SV_MAX_KEY_COLS];   // nome della colonna, o "a,b" per una chiave composta
} MemIndex;
extern MemIndex* g_mem_indexes;
typedef struct { int cols[SV_MAX_KEY_COLS]; int n; bool primary; const char* name; } KeyDef;

bool default_is_now(const char* d);
QueryResult* exec_describe(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_show(ExecCtx* ctx, ASTNode* n);
bool is_text_col(const Column* c);
bool like_match_esc(const char* s, const char* p, char esc);
bool priv_any(const ExecCtx* x, const char* db, const char* table);
bool executor_cols_ok(const ExecCtx* x, const char* db, const TableSchema* ts, unsigned priv, const char* const* names, int n,
                      char* err, size_t errn);
QueryResult* run_select_ex(ExecCtx* ctx, ASTNode* n, int depth, bool explain, bool analyze);
int table_keys(const TableSchema* ts, KeyDef* out, int max);
QueryResult* text_result(int ncols, const char* const* names);
bool text_row(QueryResult* r, int* cap, const char* const* vals);

// ── alberi su disco degli indici (memindex.c) ──
typedef struct KeyChecks KeyChecks;
#define TREE_ORD 0x80
#define TREE_DUPS 0x40
#define TREE_TXT 0x20                                         // chiavi di testo: ordine dei byte = ordine di ORDER BY
bool tkey_txt_ok(const char* k, bool ci);                    // chiave di testo (piegata se ci) nell'ordine dei byte = ORDER BY
#define TREE_DUPS_HI "\x01zzzzzzzzzzzz"                       // dopo ogni suffisso (cifre esadecimali < 'z')
typedef struct { RID* r; int n, cap; bool oom; } RidAcc;
struct KeyChecks { int n; struct { int cols[SV_MAX_KEY_COLS]; int ncols; bool pk; const char* name; StrMap seen; } k[]; };
extern _Thread_local unsigned g_stmt_gen;   // statement corrente (memindex.c)

bool col_is_indexed(const TableSchema* ts, int ci);
bool func_is_pure(const char* name);
bool key_is_long(const char* s, size_t n);
const char* keychecks_add(KeyChecks* kc, const TableSchema* ns, const Tuple* nt, int conv, char* msg, size_t mn);
void keychecks_free(KeyChecks* kc);
KeyChecks* keychecks_new(const TableSchema* ns, int conv);
MemIndex* mi_get(ExecCtx* ctx, const char* db, TableSchema* ts, int ci);
MemIndex* mi_get_cols(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int ncols);
void mi_invalidate_table(const char* db, const char* table);
void mi_index_changed(const char* db, const char* table);
typedef struct MiRebuild MiRebuild;            // indici rifatti durante la riscrittura di una tabella (P7)
MiRebuild* mi_rebuild_begin(ExecCtx* ctx, const char* db, const TableSchema* ts, const TableSchema* ns, const int* map);
void mi_rebuild_add(MiRebuild** mr, const TableSchema* ns, const Tuple* nt, RID rid);
void mi_rebuild_publish(MiRebuild* mr);
void mi_rebuild_free(MiRebuild* mr);
const RidList* mi_lookup(MemIndex* ix, const char* key);
void mi_on_delete(const char* db, TableSchema* ts, const Tuple* t, RID rid);
void mi_on_insert(const char* db, TableSchema* ts, const Tuple* t, RID rid);
void mi_on_update(const char* db, TableSchema* ts, const Tuple* old, const Tuple* nt, RID rid, RID nrid);
MemIndex* mi_peek(const char* db, const char* table, const char* col);
bool mi_tree_walk(MemIndex* ix, const char* lo, const char* hi, bool desc,
                  bool (*fn)(void* ctx, const char* key, const RID* rids, int n), void* ctx);
bool mi_range(MemIndex* ix, bool numeric, const EvalVal* lo, const EvalVal* hi, RID** out, int* nout);
bool rid_acc_cb(void* ctx, const char* key, const RID* rids, int n);
bool col_is_spatial(const TableSchema* ts, int ci);
bool sp_query(ExecCtx* ctx, const char* db, TableSchema* ts, int ci, const double q[4], uint32_t srid, RID** out, int* nout);
void sp_invalidate_all(void);
void sp_invalidate_table(const char* db, const char* table);
void sp_on_write(const char* db, TableSchema* ts, const Tuple* old, RID orid, const Tuple* nt, RID nrid);
// P4.3: indice FULLTEXT in memoria (fulltext_index.c) e candidati di MATCH ... AGAINST (eval.c)
bool fti_covers(TableSchema* ts, const int* cols, int nc);
bool fti_lookup(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int nc, const char* w, size_t wl, bool prefix,
                RID** out, int* nout, long long* ndocs);
int fti_ridcmp(const void* a, const void* b);
void fti_invalidate_all(void);
void fti_invalidate_table(const char* db, const char* table);
void fti_on_write(const char* db, TableSchema* ts, const Tuple* old, RID orid, const Tuple* nt, RID nrid);
bool ft_match_rids(ExecCtx* x, const char* db, TableSchema* ts, ASTExpr* e, EvalCtx* c, RID** out, int* nout);
int tree_for(const TableSchema* ts, int col);
void tree_mark_bad(uint32_t root);
int tree_probe(ExecCtx* x, const char* db, TableSchema* ts, int col, const char* key, RID** r, int* n);
void trees_on_write(ExecCtx* ctx, TableSchema* ts);
void owner_announce(ExecCtx* ctx, uint32_t root, uint32_t page);   // P1.24, prima di una riga nel log
bool tuple_key(const TableSchema* ts, const Tuple* t, const int* cols, int ncols, char* buf, size_t n);

bool infoschema_open(ExecCtx* x, Source* s, const char* table, char* err, size_t errn);
const char* infoschema_table_name(int i);           // tabelle di information_schema (NULL oltre l'ultima)
bool sysschema_open(ExecCtx* x, Source* s, int sch, const char* table, char* err, size_t errn);   // sch da catalog_sys_schema
const char* sysschema_table_name(int sch, int i);   // tabelle dello schema di sistema sch (NULL oltre l'ultima)
bool source_push(Source* s, Tuple* t, RID rid, int* cap);
extern _Thread_local int g_infoschema;
extern _Thread_local bool g_mysql_mode;


// ── piano ed esecuzione di una SELECT (select.c) ──
typedef SortKey OVal;
// sarena: i testi delle righe stanno tutti in sa (righe del risultato di una SELECT, orows_set): niente free per
// valore. Chi sposta righe in un altro ORows ne copia i testi (rows_append)
// sref: i testi delle colonne di una SELECT su una tabella restano quelli delle righe lette (vivono fino a plan_free)
typedef struct { OVal* v; int nrows, ncols, cap; Arena sa; bool sarena, sref; } ORows;
typedef struct {
    ASTExpr* e;
    bool     owned;          // creata per espandere *
    char     name[2 * SV_MAX_NAME_LEN + 2];
    int      src_type;       // tipo della colonna se è un riferimento diretto, altrimenti -1
    bool     qualified;      // name = "alias.colonna" scritto da SegVault (colonne omonime di più tabelle)
} OutCol;
typedef struct { ASTExpr** v; int n, cap; } ExprVec;
struct SelectPlan {
    ExecCtx*  x;
    ASTNode*  n;
    int       depth;
    bool      may_yield;     // le sue scansioni possono cedere il motore (query principale e sorgenti materializzate)
    CteScope  scope;
    // array per sorgente (P3.12): cap_src elementi in un solo blocco (srcblk), quanti le tabelle della query
    void*     srcblk;
    int       cap_src;
    Source* src;
    int       nsrc;
    OutCol*   out;               // nout colonne di output (lista dinamica: fino a SV_MAX_COLUMNS, P1.11)
    int       nout, cap_out;
    ASTExpr** sel;               // le loro espressioni (stessa capacità di out)
    bool      grouped;
    bool      row_having;        // HAVING senza GROUP BY né aggregati: filtra riga per riga (un gruppo per riga, come MySQL)
    struct GroupAggs* gaggs;    // P1.14: aggregati calcolati durante la scansione (NULL = sui gruppi di righe)
    bool      correlated;        // usa colonne di una query esterna: rieseguita per ogni riga esterna
    bool      compound;          // primo ramo di UNION / INTERSECT / EXCEPT
    struct SelectPlan* next_arm; // ramo successivo
    int*      corder;                 // ORDER BY dell'operazione insiemistica: colonna di output (num_order)
    // dove si applica ogni condizione
    ExprVec* pre_static;  // filtri della sorgente valutati durante la lettura
    ExprVec* pre_dyn;     // filtri della sorgente che usano la query esterna
    ExprVec* jcond;       // condizioni del join con la sorgente k
    ExprVec   resid;                    // resto della WHERE (dopo i join)
    // ricerca per chiave nella sorgente: colonna = espressione senza colonne della sorgente
    int* probe_col;
    ASTExpr** probe_key;
    bool* probe_dyn;
    bool* used_index;
    bool* used_tree;     // la ricerca per chiave ha usato l'albero su disco (P1.6)
    int       batch;                      // righe per blocco della lettura (0 = tutte insieme)
    bool      sort_keys_out;              // P1.14: chiavi di ORDER BY in coda alle righe, non ordinate (ordinamento esterno)
    bool      stream_next;                // P1.14: blocco successivo di uno streaming: si rilegge solo la sorgente 0
    struct JPipe* jstream;                // P1.14: join a blocchi, tabelle hash delle sorgenti 1.. tenute fra i blocchi
    int       jparts, jpass;              // P6: join a passate (jparts > 1): si leggono solo le righe con hash della chiave % jparts == jpass
    int       jkc[2], jsrc;               // P6: colonna della chiave del join nelle sorgenti 0 e jsrc (la sorgente divisa)
    struct JoinAgg* jagg;                 // P10: GROUP BY su un join a blocchi, gruppi tenuti fra i blocchi e le passate
    StrMap    jdist;                      // P10: SELECT DISTINCT su un join a blocchi, firme delle righe già uscite
    // scansione per intervallo con l'indice: colonna >, >=, <, <=, BETWEEN costanti
    int* range_col;
    ASTExpr** range_lo;
    ASTExpr** range_hi;
    ASTExpr** ft_match;      // P4.3: MATCH ... AGAINST su un indice FULLTEXT di s (range_col = sua prima colonna)
    ASTExpr** spat_key;      // P4.2: range_col è una colonna con indice SPATIAL e questa la geometria costante
    long* range_rows;   // righe trovate con l'indice (-1 = indice non usato)
    long* probe_rows;   // righe trovate dalla ricerca per chiave nell'indice (-1 = non fatta)
    StrMap* pmap;
    int** pnext;
    bool      loaded;
    // risultato di una subquery non correlata
    ORows     cache;
    bool      cache_ok;
    int       cache_stop;
    StrMap    inset;                    // IN (SELECT ...): valori del risultato
    int       inset_class;              // 1 numeri, 2 testi, 3 misto
    bool      inset_null;
    bool      inset_ci;                // i valori della subquery vengono da una colonna _ci
    bool      inset_built;
    long      execs;                    // esecuzioni (EXPLAIN delle subquery)
    // NATURAL / USING: copia di destra di una colonna unita -> colonna di sinistra (BOUND_MAKE(s, c))
    int** using_left;   // per sorgente, colonne della sorgente (NULL = nessuna colonna unita)
    int* using_n;
    // funzioni finestra della query
    ASTExpr*  wins[64];           // funzioni finestra della query (P3.12: erano 16)
    int       nwins;
    // righe reali per EXPLAIN ANALYZE (sommate su tutte le esecuzioni)
    long* st_scanned;  // righe lette dalla tabella
    long* st_loaded;   // righe dopo i filtri della lettura
    long* st_dyn;      // righe dopo i filtri correlati
    long* st_join;     // combinazioni dopo il join con la sorgente k
    long      st_resid, st_groups, st_having, st_out;
    double    st_ms;
    char      err[300];
};


void bind_error(BindCtx* b, const char* msg);
static inline CellType cell_type_of(DataType t) {
    switch (t) {
        case SV_TYPE_INT: case SV_TYPE_BIGINT:     return CELL_TYPE_INT;
        case SV_TYPE_FLOAT: case SV_TYPE_DECIMAL:  return CELL_TYPE_FLOAT;
        case SV_TYPE_BOOL:                         return CELL_TYPE_BOOL;
        case SV_TYPE_DATE: case SV_TYPE_DATETIME:  return CELL_TYPE_DATE;
        case SV_TYPE_BLOB:                         return CELL_TYPE_BLOB;
        default:                                   return CELL_TYPE_STRING;
    }
}
void collect_conj(ASTExpr* e, ExprVec* out);
bool expr_has_agg(const ASTExpr* e);
void expr_refs(const ASTExpr* e, uint64_t* mask, bool* outer, bool* opaque);
static inline bool is_int_type(DataType t) { return t == SV_TYPE_INT || t == SV_TYPE_BIGINT; }
// intero il cui ordine è quello di un int64 con segno: BIGINT UNSIGNED no (da 2^63 i valori sono salvati negativi)
static inline bool int_signed_order(const Column* c) {
    return is_int_type(c->type) && !(c->type == SV_TYPE_BIGINT && (c->flags & COLF_UNSIGNED));
}
void need_minus(uint8_t* need, int s, const struct ASTExpr* e);
static inline OVal* orow(const ORows* r, int i) { return r->v + (size_t)i * (size_t)(r->ncols > 0 ? r->ncols : 1); }
void orows_free(ORows* r);
void orows_put(ORows* r, SortKey* k, const EvalVal* v, bool ref);   // ref: il testo non si copia (sref)
void orows_set(ORows* r, SortKey* k, const EvalVal* v);   // nell'arena di r se sarena, altrimenti key_set
bool plan_add_window(SelectPlan* p, ASTExpr* w);
void plan_free(SelectPlan* p);
void join_stream_free(SelectPlan* p);
void join_agg_free(SelectPlan* p);
bool join_gaggs_ok(SelectPlan* p);
bool join_distinct_ok(SelectPlan* p);
void plan_free_void(void* p);
int plan_join_type(const SelectPlan* p, int s);
int plan_joined_copy(const SelectPlan* p, int s, int c, int* rk, int* rc);
void plan_mark_correlated(SelectPlan* p);
SelectPlan* plan_prepare(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes, char* err, size_t errn);
int plan_using_left(const SelectPlan* p, int s, int c);
int plan_width(const SelectPlan* p);
bool probe_text_ci(const EvalVal* v, DataType col, char* buf, size_t n, bool ci);
bool query_exec(SelectPlan* p, EvalCtx* outer, int stop_after, ORows* res);
QueryResult* rows_result_ex(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows, bool one_block);
bool query_exec_all(SelectPlan* p, EvalCtx* outer, ORows* res);                         // a blocchi se si può (P1.14)
struct DirectOut* direct_try(SelectPlan* p);                   // C2: NULL = la query passa dalla strada normale
int direct_row(struct DirectOut* d, const Tuple* view);        // come view_push: -1 senza memoria, 1 scritta
bool direct_attach(struct DirectOut* d, QueryResult* r);       // righe al posto di quelle (vuote) di r
void direct_free(struct DirectOut* d);
QueryResult* stream_select_try(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth);   // NULL = non in streaming
QueryResult* run_select(ExecCtx* ctx, ASTNode* n, int depth, bool explain);
void source_free(Source* s);
bool source_load(ExecCtx* ctx, const char* db, Source* s, ASTExpr* where_for_index, char* plan, size_t plann);

extern void (*g_yield_hook)(void);     // P1.17 fase 2: cessione del motore alle letture (executor.c)

#define MAX_VIEW_DEPTH   16           // viste dentro viste
#define MAX_JOIN_PTRS    (1L << 28)   // puntatori tenuti in memoria da un join materializzato (2 GiB)

// combinazioni di righe (una tupla per sorgente) e stato di un ramo della SELECT (select.c)
typedef struct { Tuple** v; int n, cap, w; } Combos;
// quante combinazioni di w tuple stanno nel budget: 268 milioni di righe da una tabella, 134 milioni da due...
static inline int combos_max(const Combos* c) { return (int)(MAX_JOIN_PTRS / (c->w > 0 ? c->w : 1)); }
static inline bool combos_full(const Combos* c) { return c->n >= combos_max(c); }
const char* combos_full_msg(const Combos* c, bool groups);   // "...too many rows (over N million)"

#define COMBO(c, i) ((c)->v + (size_t)(i) * (size_t)(c)->w)

typedef struct {
    Combos     combos;
    Tuple**    frows[MAX_SOURCES];
    bool       fown[MAX_SOURCES];
    int        fn[MAX_SOURCES];
    Tuple***   groups_buf;
    int*       group_start;
    int*       group_size;
    int*       units;
    SortKey*   keys;
    int        nkeys_alloc;
    Tuple**    null_combo;
    SortKey*   winv[16];      // valori delle funzioni finestra, per unità
    int        nwinv;          // unità per funzione
} ArmState;

// ultimo conflitto di chiave di un INSERT (per INSERT IGNORE / REPLACE / ON DUPLICATE KEY UPDATE): colonne della
// chiave e valori della riga proposta (testo; NULL = SQL NULL). Di executor.c, letto da dml.c
typedef struct {
    bool  set;
    int   nkey, keycols[SV_MAX_KEY_COLS];
    int   ncols;
    char* text[SV_MAX_COLUMNS];
} DupConflict;
extern _Thread_local DupConflict g_dup;

// ── funzioni condivise fra i file delle query (select*.c, explain.c; CR-M6) ──
int utf8_chars(const char* s);
const char* utf8_at(const char* s, int ci);
void tb_result(EvalCtx* c, EvalVal* out, TextBuf* t);
extern ExecNamedLockHook g_nlock_hook;                  // impostato una volta da db_init;
void ev_unsigned(EvalCtx* c, EvalVal* out, uint64_t r);
extern _Thread_local int g_nl_preset;
int weekday_mon0(const MyDT* t);
long long tz_offset(time_t at);
bool tnorm_text(const char* sv, int kind, char* buf, size_t n);
bool str_to_date(const char* s, const char* fmt, MyDT* t);
int mysql_week(const MyDT* t, int mode, int* year_out);
void mydt_text(const MyDT* t, bool with_time, char* out, size_t n);
long long mydt_secs(const MyDT* t);
void mydt_from_secs(long long secs, MyDT* t);
bool mydt_add(MyDT* t, const char* unit, const char* val, int sign);
void md5_bytes(const uint8_t* msg, size_t len, uint8_t out[16]);
void local_now(MyDT* t, bool utc);
void hex_into(TextBuf* tb, const uint8_t* p, size_t n);
int days_in_month(int y, int m);
long long days_from_civil(long long y, int m, int d);
int day_of_year(const MyDT* t);
void date_format_into(const MyDT* t, const char* fmt, TextBuf* tb);
uint32_t crc32_bytes(const uint8_t* p, size_t n);
extern const char* const MONTH_NAMES[];
extern const char* const DAY_NAMES[];
extern const char B64[];
void wal_log_ser(ExecCtx* ctx, uint8_t type, RID rid, const Tuple* newt, const Tuple* oldt, TableSchema* ts, uint8_t* ser, size_t serl);
void value_copy(Value* dst, const Value* src, DataType t);
const char* validate_inserts(ExecCtx* ctx, Database* db, TableSchema* ts, Tuple** rows, int nrows, char* msg, size_t mn);
QueryResult* unknown_column_error(const char* col, const char* clause);
Tuple* tuple_clone(const Tuple* t, const TableSchema* ts);
int new_root_page(ExecCtx* ctx, uint32_t* pid);     // radice nuova registrata nel log (P1.11);
bool is_default_expr(const ASTExpr* e);
bool has_generated(const TableSchema* ts);
const char* gen_compute(ExecCtx* ctx, TableSchema* ts, Tuple* t, char* msg, size_t mn);
QueryResult* exec_update(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_select_into(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_insert_mysql(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_load_data(ExecCtx* ctx, ASTNode* n);   // P4.6
QueryResult* exec_insert(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_dml_multi(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_delete(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_alter_table(ExecCtx* ctx, ASTNode* n);
// funcindex.c (P4.26): le parti (espressione) di una chiave diventano colonne calcolate nascoste e cols[k] prende il
// loro nome; NULL o il messaggio. func_index_drop_hidden toglie quelle di un indice eliminato
const char* func_index_columns(ExecCtx* ctx, const char* db, const char* table, const char* index, int fulltext,
                               char (*cols)[SV_MAX_NAME_LEN], int ncols, char* msg, size_t mn);
void        func_index_drop_hidden(ExecCtx* ctx, const char* db, const char* table, const Index* ix);
void        func_index_rewrite(ASTExpr** where, BindCtx* b);   // WHERE: espressioni degli indici funzionali → colonna
const char* ev_store_text(const EvalVal* v);
void dup_clear(void);
const char* cs_validate(ChangeSet* cs, char* msg, size_t mn);
void cs_free(ChangeSet* cs);
const char* cs_cascade(ChangeSet* cs, char* msg, size_t mn);
int cs_apply(ChangeSet* cs, char* msg, size_t mn, const char** fail);
int cs_add(ChangeSet* cs, TableSchema* ts, RID r, Tuple* old, Tuple* nt, bool owns_old, bool direct);
void col_now_text(const char* fn, DataType t, char* out, size_t n);
void cap_add(const ExecCtx* ctx, const TableSchema* ts, const Tuple* t);
const char* add_constraint(ExecCtx* ctx, Database* db, TableSchema* ts, ConstraintDef* d, char* msg, size_t mn);
void key_set(SortKey* k, const EvalVal* v);
bool combos_push(Combos* c, Tuple** base, int k, Tuple* row);
void arm_set_unit(SelectPlan* p, ArmState* st, EvalCtx* ec, int u);
bool xv_all_true(const ExprVec* xv, EvalCtx* c);
bool window_compute(SelectPlan* p, ArmState* st, EvalCtx* ec, ASTExpr* w, const int* units, int n, SortKey* vals);
bool rows_append(ORows* dst, ORows* src, int i);
size_t row_sig(const OVal* row, int ncols, char* buf, size_t cap);
bool range_worth(const Source* S, int n);
bool range_rids(SelectPlan* p, int s, EvalCtx* ec, RID** rids, int* n);
void pool_reset(Source* S);
QueryResult* plan_explain(SelectPlan* p, bool analyze, long result_rows);
void oval_copy(SortKey* dst, const SortKey* src);
const char* out_type_name(const SelectPlan* p, int j, const ORows* rows, bool for_schema);
OVal* orows_add(ORows* r);
bool lit_number(const ASTExpr* e, double* v);
const char* lateral_rows(SelectPlan* p, int k, Tuple** base, EvalCtx* outer, Tuple*** rows, int* nrows, char* err, size_t errn);
const char* lateral_join_step(SelectPlan* p, EvalCtx* ec, Combos* in, Combos* out, int k, JoinType jt, ExprVec* conds);
int key_cmp(const SortKey* a, const SortKey* b);
bool is_text_type(DataType t);
void gaggs_free(struct GroupAggs* g);
bool find_hash_cond(ExprVec* conds, int k, Source* src, int* nk_col, int* other_src, int* other_col);
bool find_hash_expr(ExprVec* conds, int k, Source* src, int* nk_col, ASTExpr** oe);
bool expr_same(const ASTExpr* a, const ASTExpr* b);
bool arm_exec(SelectPlan* p, EvalCtx* outer, int stop_after, bool apply_order, ORows* res);

#endif
