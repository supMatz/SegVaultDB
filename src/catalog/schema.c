#include "schema.h"
#include <string.h>
#include <stddef.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include "platform_compat.h"
#include "sv_alloc.h"

int datatype_size(DataType t) {
    switch (t) {
        case SV_TYPE_INT:      return 4;
        case SV_TYPE_BIGINT:   return 8;
        case SV_TYPE_FLOAT:    return 8;
        case SV_TYPE_BOOL:     return 1;
        // DATE, DATETIME, DECIMAL, BLOB, VARCHAR, CHAR, TEXT: memorizzati come testo
        // con prefisso di lunghezza (dimensione variabile)
        default:               return 0;
    }
}

const char* datatype_name(DataType t) {
    switch (t) {
        case SV_TYPE_INT:      return "INT";
        case SV_TYPE_BIGINT:   return "BIGINT";
        case SV_TYPE_FLOAT:    return "FLOAT";
        case SV_TYPE_VARCHAR:  return "VARCHAR";
        case SV_TYPE_CHAR:     return "CHAR";
        case SV_TYPE_TEXT:     return "TEXT";
        case SV_TYPE_BOOL:     return "BOOL";
        case SV_TYPE_DATE:     return "DATE";
        case SV_TYPE_DATETIME: return "DATETIME";
        case SV_TYPE_BLOB:     return "BLOB";
        case SV_TYPE_DECIMAL:  return "DECIMAL";
        default:               return "UNKNOWN";
    }
}

// ── tabelle: memoria delle colonne ───────────────────────────────

// blocco di una tabella di lavoro: struttura, indici, vincoli, colonne (offset allineati a 16). Indici e vincoli
// solo quanti ne chiede chi la crea (P3.12: prima sempre 16 + 16, ~30 KB azzerati per ogni risultato intermedio,
// vista, CTE o variabile di routine che non ne ha nessuno)
#define SN_AL(x) (((x) + 15) & ~(size_t)15)
#define SN_IDX   SN_AL(sizeof(TableSchema))
#define SN_CON(ni)     SN_AL(SN_IDX + sizeof(Index) * (size_t)(ni))
#define SN_COL(ni, nk) SN_AL(SN_CON(ni) + sizeof(Constraint) * (size_t)(nk))

TableSchema* schema_new_aux(int cap, int ni, int nk) {
    if (cap < 0) cap = 0;
    if (ni < 0) ni = 0;
    if (nk < 0) nk = 0;
    if (ni > SV_MAX_INDEXES) ni = SV_MAX_INDEXES;
    if (nk > SV_MAX_CONSTRAINTS) nk = SV_MAX_CONSTRAINTS;
    uint8_t* b = sv_try_calloc(1, SN_COL(ni, nk) + sizeof(Column) * (size_t)cap);
    if (!b) return NULL;
    TableSchema* t = (TableSchema*)b;
    t->columns = cap ? (Column*)(b + SN_COL(ni, nk)) : NULL;
    t->cap_columns = cap;
    t->own_columns = 0;
    t->indexes = ni ? (Index*)(b + SN_IDX) : NULL;
    t->cap_indexes = ni;
    t->constraints = nk ? (Constraint*)(b + SN_CON(ni)) : NULL;
    t->cap_constraints = nk;
    t->own_aux = 0;
    return t;
}

TableSchema* schema_new(int cap) { return schema_new_aux(cap, 0, 0); }

// almeno n posti in *arr (allocazione a parte: own_aux), al più max
static bool aux_reserve(void** arr, int* cap, int n, int max, size_t elem, bool own) {
    if (n <= *cap) return true;
    if (!own || n > max) return false;
    int nc = *cap ? *cap * 2 : 2;
    while (nc < n) nc *= 2;
    if (nc > max) nc = max;
    void* nv = sv_try_realloc(*arr, elem * (size_t)nc);
    if (!nv) return false;
    memset((uint8_t*)nv + elem * (size_t)*cap, 0, elem * (size_t)(nc - *cap));
    *arr = nv;
    *cap = nc;
    return true;
}

static bool reserve_indexes(TableSchema* t, int n) {
    return aux_reserve((void**)&t->indexes, &t->cap_indexes, n, SV_MAX_INDEXES, sizeof(Index), t->own_aux);
}
static bool reserve_constraints(TableSchema* t, int n) {
    return aux_reserve((void**)&t->constraints, &t->cap_constraints, n, SV_MAX_CONSTRAINTS, sizeof(Constraint), t->own_aux);
}

Index* schema_add_index(TableSchema* ts) {
    if (!ts || !reserve_indexes(ts, ts->num_indexes + 1)) return NULL;
    Index* x = &ts->indexes[ts->num_indexes++];
    memset(x, 0, sizeof(*x));
    return x;
}

Constraint* schema_add_constraint(TableSchema* ts) {
    if (!ts || !reserve_constraints(ts, ts->num_constraints + 1)) return NULL;
    Constraint* k = &ts->constraints[ts->num_constraints++];
    memset(k, 0, sizeof(*k));
    return k;
}

bool schema_assign(TableSchema* dst, const TableSchema* src) {
    if (!dst || !src) return false;
    if (dst == src) return true;
    int n = src->num_columns > 0 ? src->num_columns : 0;
    if (n > dst->cap_columns) {
        if (!dst->own_columns && dst->columns) return false;          // colonne nel blocco: non crescono
        int nc = dst->cap_columns ? dst->cap_columns : 8;
        while (nc < n) nc *= 2;
        Column* nv = sv_try_realloc(dst->own_columns ? dst->columns : NULL, sizeof(Column) * (size_t)nc);
        if (!nv) return false;
        dst->columns = nv;
        dst->cap_columns = nc;
        dst->own_columns = 1;
    }
    int ni = src->num_indexes > 0 ? src->num_indexes : 0, nk = src->num_constraints > 0 ? src->num_constraints : 0;
    if (!reserve_indexes(dst, ni) || !reserve_constraints(dst, nk)) return false;
    Column* cols = dst->columns;
    int cap = dst->cap_columns;
    uint8_t own = dst->own_columns, own_aux = dst->own_aux;
    Index* idx = dst->indexes;
    Constraint* con = dst->constraints;
    int capi = dst->cap_indexes, capk = dst->cap_constraints;
    memmove(cols ? cols : (Column*)NULL, src->columns, sizeof(Column) * (size_t)n);   // prima delle altre: src può essere dst
    if (ni) memmove(idx, src->indexes, sizeof(Index) * (size_t)ni);
    if (nk) memmove(con, src->constraints, sizeof(Constraint) * (size_t)nk);
    *dst = *src;
    dst->columns = cols;
    dst->cap_columns = cap;
    dst->own_columns = own;
    dst->num_columns = n;
    dst->own_aux = own_aux;
    dst->indexes = idx;
    dst->cap_indexes = capi;
    dst->num_indexes = ni;
    dst->constraints = con;
    dst->cap_constraints = capk;
    dst->num_constraints = nk;
    return true;
}

TableSchema* schema_dup(const TableSchema* src, int extra) {
    if (!src) return NULL;
    TableSchema* t = schema_new_aux(src->num_columns + (extra > 0 ? extra : 0), src->num_indexes, src->num_constraints);
    if (t && !schema_assign(t, src)) { free(t); return NULL; }
    return t;
}

Column* schema_add_column(TableSchema* ts) {
    if (!ts || ts->num_columns >= SV_MAX_COLUMNS) return NULL;
    if (ts->num_columns >= ts->cap_columns) {
        if (!ts->own_columns && ts->columns) return NULL;
        int nc = ts->cap_columns ? ts->cap_columns * 2 : 16;
        Column* nv = sv_try_realloc(ts->own_columns ? ts->columns : NULL, sizeof(Column) * (size_t)nc);
        if (!nv) return NULL;
        ts->columns = nv;
        ts->cap_columns = nc;
        ts->own_columns = 1;
    }
    Column* c = &ts->columns[ts->num_columns++];
    memset(c, 0, sizeof(*c));
    return c;
}

void schema_release(TableSchema* ts) {
    if (!ts) return;
    if (ts->own_columns) free(ts->columns);
    ts->columns = NULL;
    ts->cap_columns = 0;
    ts->own_columns = 0;
    if (ts->own_aux) {
        free(ts->indexes);
        free(ts->constraints);
        ts->indexes = NULL;
        ts->constraints = NULL;
        ts->cap_indexes = ts->cap_constraints = 0;
        ts->num_indexes = ts->num_constraints = 0;
    }
}

// tabella del catalogo: struttura e colonne sue
static TableSchema* table_alloc(void) {
    TableSchema* t = sv_try_calloc(1, sizeof(TableSchema));
    if (t) t->own_columns = t->own_aux = 1;
    return t;
}

static void table_free(TableSchema* t) {
    if (!t) return;
    schema_release(t);
    free(t);
}

// ── liste dinamiche ──────────────────────────────────────────────

static bool grow(void** arr, int* cap, int need, size_t elem) {
    if (need <= *cap) return true;
    int nc = *cap ? *cap : 8;
    while (nc < need) nc *= 2;
    void* nv = sv_try_realloc(*arr, elem * (size_t)nc);
    if (!nv) return false;
    memset((uint8_t*)nv + elem * (size_t)*cap, 0, elem * (size_t)(nc - *cap));
    *arr = nv;
    *cap = nc;
    return true;
}

static void db_clear(Database* d) {
    for (int i = 0; i < d->num_tables; i++) table_free(d->tables[i]);
    free(d->tables);
    free(d->views);
    free(d->routines);
    free(d->triggers);
    free(d->events);
    memset(d, 0, sizeof(*d));
}

RoutineSchema* catalog_new_routine(Database* d) {
    if (!d || !grow((void**)&d->routines, &d->cap_routines, d->num_routines + 1, sizeof(RoutineSchema))) return NULL;
    RoutineSchema* r = &d->routines[d->num_routines++];
    memset(r, 0, sizeof(*r));
    return r;
}

EventSchema* catalog_new_event(Database* d) {
    if (!d || !grow((void**)&d->events, &d->cap_events, d->num_events + 1, sizeof(EventSchema))) return NULL;
    EventSchema* e = &d->events[d->num_events++];
    memset(e, 0, sizeof(*e));
    return e;
}

TriggerSchema* catalog_new_trigger(Database* d) {
    if (!d || !grow((void**)&d->triggers, &d->cap_triggers, d->num_triggers + 1, sizeof(TriggerSchema))) return NULL;
    TriggerSchema* g = &d->triggers[d->num_triggers++];
    memset(g, 0, sizeof(*g));
    return g;
}

// tabella nuova in fondo al database (copia profonda di src); NULL senza memoria
static TableSchema* db_push_table(Database* d, const TableSchema* src) {
    if (!grow((void**)&d->tables, &d->cap_tables, d->num_tables + 1, sizeof(TableSchema*))) return NULL;
    TableSchema* t = table_alloc();
    if (!t) return NULL;
    if (src && !schema_assign(t, src)) { table_free(t); return NULL; }
    d->tables[d->num_tables++] = t;
    return t;
}

static Database* cat_push_db(Catalog* c) {
    if (!grow((void**)&c->databases, &c->cap_databases, c->num_databases + 1, sizeof(Database))) return NULL;
    Database* d = &c->databases[c->num_databases++];
    memset(d, 0, sizeof(*d));
    return d;
}

Catalog* catalog_create(void) {
    Catalog* c = (Catalog*)sv_try_calloc(1, sizeof(Catalog));
    if (!c) return NULL;
    c->num_databases = 0;
    c->current_db    = -1;
    c->next_page_id  = 1;
    return c;
}

void catalog_free(Catalog* c) {
    if (!c) return;
    for (int i = 0; i < c->num_databases; i++) db_clear(&c->databases[i]);
    free(c->databases);
    free(c);
}

// ── persistenza del catalogo ─────────────────────────────────────
// Formato v6 (SegVault 1.4, P1.11): ogni campo scritto esplicitamente (interi little-endian a larghezza fissa,
// testi come lunghezza + byte), indipendente dalla disposizione delle struct in memoria e dal compilatore.
//   "SVCAT2\0\0"  uint32 versione  int32 num_databases  int32 current_db  uint32 next_page_id
//   per ogni database: testo nome, poi tabelle, viste, routine, trigger (ognuno con il suo numero davanti)
//   in coda "CRC1" + CRC-32 di tutto quello che precede.
// Le versioni 1..5 (le struct C scritte così come erano in memoria) si leggono ancora; il prossimo
// salvataggio le riscrive nel formato v6.

#define CAT_MAGIC   "SVCAT2\0\0"
#define CAT_VERSION 10u  // v3: il flag "nullable" delle colonne è significativo (NOT NULL applicato)
                         // v4: vincoli (PRIMARY KEY composta, UNIQUE, FOREIGN KEY, CHECK) in coda a TableSchema
                         // v5: tipo SQL originale e flag delle colonne, colonne degli indici, collation
                         // v6: codifica esplicita, liste dinamiche (più di 64 colonne / 256 tabelle / 64 database)
                         // v7: indici su disco (B+tree scritti al checkpoint) in coda a ogni tabella
                         // v8: ultima pagina della catena (e sua radice) in coda a ogni tabella
                         // v9: eventi (CREATE EVENT) dopo i trigger di ogni database
                         // v10: indici INVISIBLE (bit 0x80 del byte fulltext)

// ── formati precedenti ──
// Index e Constraint come erano su disco fino alla v7 (8 colonne di chiave): solo per leggere i formati fissi v4 / v5
typedef struct {
    char     name[SV_V5_NAME_LEN];
    char     col_name[SV_V5_NAME_LEN];
    bool     unique;
    char     type[16];
    uint32_t root_page_id;
    uint8_t  ncols;
    uint8_t  fulltext;
    char     cols[SV_V5_KEY_COLS][SV_V5_NAME_LEN];
} IndexV5;
typedef struct {
    char     name[SV_V5_NAME_LEN];
    uint8_t  kind, ncols, on_delete, on_update;
    uint8_t  cols[SV_V5_KEY_COLS];
    char     ref_table[SV_V5_NAME_LEN];
    char     ref_cols[SV_V5_KEY_COLS][SV_V5_NAME_LEN];
    char     check[SV_CHECK_LEN];
} ConstraintV5;

// nomi dei formati fissi: 64 byte su disco, SV_MAX_NAME_LEN in memoria
static void name_from_v5(char* dst, const char* src) {
    memcpy(dst, src, SV_V5_NAME_LEN);
    dst[SV_V5_NAME_LEN - 1] = '\0';
}
// Column, ViewSchema, RoutineSchema, TriggerSchema con i nomi di 64 byte dei formati v1-v5
typedef struct {
    char       name[SV_V5_NAME_LEN];
    DataType   type;
    int        size, decimal_prec;
    bool       nullable, primary_key, auto_increment, unique, has_default;
    char       default_val[128];
    char       comment[256];
    char       sqltype[48];
    uint8_t    flags;
} ColumnV5;
typedef struct { char name[SV_V5_NAME_LEN]; char definition[SV_MAX_SQL_LEN]; } ViewSchemaV5;
typedef struct { char name[SV_V5_NAME_LEN]; bool is_function; char body[SV_MAX_SQL_LEN]; char return_type[64]; } RoutineSchemaV5;
typedef struct {
    char name[SV_V5_NAME_LEN]; char table_name[SV_V5_NAME_LEN]; bool before; char event[16]; char body[SV_MAX_SQL_LEN];
} TriggerSchemaV5;

static void column_from_v5(Column* c, const ColumnV5* o) {
    memset(c, 0, sizeof(*c));
    name_from_v5(c->name, o->name);
    c->type = o->type; c->size = o->size; c->decimal_prec = o->decimal_prec;
    c->nullable = o->nullable; c->primary_key = o->primary_key; c->auto_increment = o->auto_increment;
    c->unique = o->unique; c->has_default = o->has_default;
    memcpy(c->default_val, o->default_val, sizeof(c->default_val));
    memcpy(c->comment, o->comment, sizeof(c->comment));
    memcpy(c->sqltype, o->sqltype, sizeof(c->sqltype));
    c->flags = o->flags;
}
static void view_from_v5(ViewSchema* v, const ViewSchemaV5* o) {
    memset(v->name, 0, sizeof(v->name));
    name_from_v5(v->name, o->name);
    memcpy(v->definition, o->definition, sizeof(v->definition));
}
static void routine_from_v5(RoutineSchema* r, const RoutineSchemaV5* o) {
    memset(r, 0, sizeof(*r));
    name_from_v5(r->name, o->name);
    r->is_function = o->is_function;
    memcpy(r->body, o->body, sizeof(r->body));
    memcpy(r->return_type, o->return_type, sizeof(r->return_type));
}
static void trigger_from_v5(TriggerSchema* t, const TriggerSchemaV5* o) {
    memset(t, 0, sizeof(*t));
    name_from_v5(t->name, o->name);
    name_from_v5(t->table_name, o->table_name);
    t->before = o->before;
    memcpy(t->event, o->event, sizeof(t->event));
    memcpy(t->body, o->body, sizeof(t->body));
}

static void index_from_v5(Index* x, const IndexV5* o) {
    memset(x, 0, sizeof(*x));
    name_from_v5(x->name, o->name); name_from_v5(x->col_name, o->col_name);
    x->unique = o->unique; memcpy(x->type, o->type, sizeof(x->type)); x->root_page_id = o->root_page_id;
    x->ncols = o->ncols <= SV_V5_KEY_COLS ? o->ncols : 0; x->fulltext = o->fulltext;
    for (int k = 0; k < SV_V5_KEY_COLS; k++) name_from_v5(x->cols[k], o->cols[k]);
}
static void cons_from_v5(Constraint* c, const ConstraintV5* o) {
    memset(c, 0, sizeof(*c));
    name_from_v5(c->name, o->name);
    c->kind = o->kind; c->ncols = o->ncols <= SV_V5_KEY_COLS ? o->ncols : 0; c->on_delete = o->on_delete; c->on_update = o->on_update;
    memcpy(c->cols, o->cols, SV_V5_KEY_COLS);
    name_from_v5(c->ref_table, o->ref_table);
    for (int k = 0; k < SV_V5_KEY_COLS; k++) name_from_v5(c->ref_cols[k], o->ref_cols[k]);
    memcpy(c->check, o->check, sizeof(c->check));
}

// v5: la TableSchema di SegVault 1.3 (64 colonne dentro la struttura)
typedef struct {
    char      name[SV_V5_NAME_LEN];
    ColumnV5  columns[64];
    int       num_columns;
    IndexV5   indexes[SV_V5_INDEXES];
    int       num_indexes;
    uint32_t  root_page_id;
    uint32_t  num_pages;
    uint64_t  num_rows;
    char      comment[256];
    int       num_constraints;
    ConstraintV5 constraints[SV_V5_CONSTRAINTS];
    char      collation[40];
    uint64_t  auto_increment;
} TableSchemaV5;
_Static_assert(sizeof(TableSchemaV5) == 62736, "TableSchemaV5: disposizione del formato v5 del catalogo");

// v1..v4: stesse strutture senza i campi della v5
typedef struct {
    char name[SV_V5_NAME_LEN]; DataType type; int size; int decimal_prec;
    bool nullable, primary_key, auto_increment, unique, has_default;
    char default_val[128]; char comment[256];
} ColumnV4;
typedef struct {
    char name[SV_V5_NAME_LEN]; char col_name[SV_V5_NAME_LEN]; bool unique; char type[16]; uint32_t root_page_id;
} IndexV4;
typedef struct {
    char name[SV_V5_NAME_LEN];
    ColumnV4 columns[64]; int num_columns;
    IndexV4 indexes[SV_V5_INDEXES]; int num_indexes;
    uint32_t root_page_id, num_pages; uint64_t num_rows; char comment[256];
    int num_constraints; ConstraintV5 constraints[SV_V5_CONSTRAINTS];
} TableSchemaV4;

// TableSchema fino alla v3: gli stessi campi della v4 senza i vincoli in coda
#define TABLE_V3_SIZE offsetof(TableSchemaV4, num_constraints)

static bool table_from_v5(TableSchema* t, const TableSchemaV5* o) {
    int n = o->num_columns >= 0 && o->num_columns <= 64 ? o->num_columns : 0;
    TableSchema* tmp = schema_new_aux(n, SV_V5_INDEXES, SV_V5_CONSTRAINTS);
    if (!tmp) return false;
    name_from_v5(tmp->name, o->name);
    for (int i = 0; i < n; i++) column_from_v5(&tmp->columns[i], &o->columns[i]);
    tmp->num_columns = n;
    for (int i = 0; i < SV_V5_INDEXES; i++) index_from_v5(&tmp->indexes[i], &o->indexes[i]);
    tmp->num_indexes = o->num_indexes >= 0 && o->num_indexes <= SV_V5_INDEXES ? o->num_indexes : 0;
    tmp->root_page_id = o->root_page_id; tmp->num_pages = o->num_pages; tmp->num_rows = o->num_rows;
    memcpy(tmp->comment, o->comment, sizeof(tmp->comment));
    tmp->num_constraints = o->num_constraints >= 0 && o->num_constraints <= SV_V5_CONSTRAINTS ? o->num_constraints : 0;
    for (int i = 0; i < SV_V5_CONSTRAINTS; i++) cons_from_v5(&tmp->constraints[i], &o->constraints[i]);
    memcpy(tmp->collation, o->collation, sizeof(tmp->collation));
    tmp->auto_increment = o->auto_increment;
    bool ok = schema_assign(t, tmp);
    free(tmp);
    return ok;
}

static bool table_from_v4(TableSchema* t, const TableSchemaV4* o) {
    TableSchemaV5* v = sv_try_calloc(1, sizeof(TableSchemaV5));
    if (!v) return false;
    memcpy(v->name, o->name, sizeof(v->name));
    v->num_columns = o->num_columns >= 0 && o->num_columns <= 64 ? o->num_columns : 0;
    for (int i = 0; i < 64; i++) {
        ColumnV5* c = &v->columns[i];
        const ColumnV4* oc = &o->columns[i];
        memcpy(c->name, oc->name, sizeof(c->name));
        c->type = oc->type; c->size = oc->size; c->decimal_prec = oc->decimal_prec;
        c->nullable = oc->nullable; c->primary_key = oc->primary_key; c->auto_increment = oc->auto_increment;
        c->unique = oc->unique; c->has_default = oc->has_default;
        memcpy(c->default_val, oc->default_val, sizeof(c->default_val));
        memcpy(c->comment, oc->comment, sizeof(c->comment));
    }
    v->num_indexes = o->num_indexes >= 0 && o->num_indexes <= SV_V5_INDEXES ? o->num_indexes : 0;
    for (int i = 0; i < SV_V5_INDEXES; i++) {
        IndexV5* x = &v->indexes[i];
        const IndexV4* ox = &o->indexes[i];
        memcpy(x->name, ox->name, sizeof(x->name));
        memcpy(x->col_name, ox->col_name, sizeof(x->col_name));
        x->unique = ox->unique;
        memcpy(x->type, ox->type, sizeof(x->type));
        x->root_page_id = ox->root_page_id;
    }
    v->root_page_id = o->root_page_id; v->num_pages = o->num_pages; v->num_rows = o->num_rows;
    memcpy(v->comment, o->comment, sizeof(v->comment));
    v->num_constraints = o->num_constraints >= 0 && o->num_constraints <= SV_V5_CONSTRAINTS ? o->num_constraints : 0;
    memcpy(v->constraints, o->constraints, sizeof(v->constraints));
    bool ok = table_from_v5(t, v);
    free(v);
    return ok;
}

// formato più vecchio (v1): la struct Catalog intera, con le TableSchema senza vincoli
typedef struct { uint8_t raw[TABLE_V3_SIZE]; } TableSchemaV3;
typedef struct {
    char           name[SV_V5_NAME_LEN];
    TableSchemaV3  tables[256];
    int            num_tables;
    ViewSchemaV5   views[64];
    int            num_views;
    RoutineSchemaV5 routines[64];
    int            num_routines;
    TriggerSchemaV5 triggers[64];
    int            num_triggers;
} DatabaseV1;
typedef struct {
    DatabaseV1  databases[64];
    int         num_databases;
    int         current_db;
    uint32_t    next_page_id;
} CatalogV1;

// CRC-32 (IEEE) di tutto il file, in coda: "CRC1" + crc. I file scritti prima della 1.3 non l'hanno
// (accettati così); le versioni precedenti leggono i campi e ignorano la coda
static uint32_t g_crc;
static uint32_t crc32_upd(uint32_t c, const void* buf, size_t n) {
    const uint8_t* p = buf;
    c = ~c;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// lettura/scrittura complete (read/write possono trasferire meno byte del richiesto)
static bool read_all(int fd, void* buf, size_t n) {
    uint8_t* p = (uint8_t*)buf;
    size_t total = n;
    while (n > 0) {
        unsigned int chunk = n > (1u << 24) ? (1u << 24) : (unsigned int)n;
        int r = (int)sv_read(fd, p, chunk);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    g_crc = crc32_upd(g_crc, buf, total);
    return true;
}

static char g_load_err[400];
const char* catalog_load_error(void) { return g_load_err; }

// nomi e testi letti dal file: sempre terminati (un file danneggiato non fa leggere oltre il campo)
static void nul_end(char* s, size_t n) { s[n - 1] = '\0'; }

static bool table_sane(TableSchema* t) {
    if (t->ntrees < 0 || t->ntrees > SV_MAX_TREES) return false;
    if (t->num_columns < 0 || t->num_columns > SV_MAX_COLUMNS || t->num_indexes < 0 || t->num_indexes > SV_MAX_INDEXES ||
        t->num_constraints < 0 || t->num_constraints > SV_MAX_CONSTRAINTS) return false;
    nul_end(t->name, sizeof(t->name));
    nul_end(t->comment, sizeof(t->comment));
    nul_end(t->collation, sizeof(t->collation));
    for (int c = 0; c < t->num_columns; c++) {
        Column* col = &t->columns[c];
        nul_end(col->name, sizeof(col->name));
        nul_end(col->comment, sizeof(col->comment));
        nul_end(col->default_val, sizeof(col->default_val));
        nul_end(col->sqltype, sizeof(col->sqltype));
    }
    for (int i = 0; i < t->num_indexes; i++) {
        Index* x = &t->indexes[i];
        nul_end(x->name, sizeof(x->name));
        nul_end(x->col_name, sizeof(x->col_name));
        nul_end(x->type, sizeof(x->type));
        if (x->ncols > SV_MAX_KEY_COLS) return false;
        for (int k = 0; k < SV_MAX_KEY_COLS; k++) nul_end(x->cols[k], sizeof(x->cols[k]));
    }
    for (int i = 0; i < t->num_constraints; i++) {
        Constraint* k = &t->constraints[i];
        if (k->ncols > SV_MAX_KEY_COLS) return false;
        nul_end(k->name, sizeof(k->name));
        nul_end(k->ref_table, sizeof(k->ref_table));
        nul_end(k->check, sizeof(k->check));
        for (int j = 0; j < SV_MAX_KEY_COLS; j++) nul_end(k->ref_cols[j], sizeof(k->ref_cols[j]));
    }
    return true;
}

static void db_sane(Database* db) {
    nul_end(db->name, sizeof(db->name));
    for (int i = 0; i < db->num_views; i++) { nul_end(db->views[i].name, sizeof(db->views[i].name)); nul_end(db->views[i].definition, sizeof(db->views[i].definition)); }
    for (int i = 0; i < db->num_routines; i++) {
        RoutineSchema* r = &db->routines[i];
        nul_end(r->name, sizeof(r->name)); nul_end(r->body, sizeof(r->body)); nul_end(r->return_type, sizeof(r->return_type));
    }
    for (int i = 0; i < db->num_triggers; i++) {
        TriggerSchema* g = &db->triggers[i];
        nul_end(g->name, sizeof(g->name)); nul_end(g->table_name, sizeof(g->table_name));
        nul_end(g->event, sizeof(g->event)); nul_end(g->body, sizeof(g->body));
    }
    for (int i = 0; i < db->num_events; i++) {
        EventSchema* e = &db->events[i];
        nul_end(e->name, sizeof(e->name)); nul_end(e->definer, sizeof(e->definer)); nul_end(e->body, sizeof(e->body));
        nul_end(e->interval, sizeof(e->interval)); nul_end(e->unit, sizeof(e->unit)); nul_end(e->comment, sizeof(e->comment));
    }
}

static bool read_i32(int fd, int32_t* v) { return read_all(fd, v, sizeof(*v)); }

// ── formato v6: lettore e scrittore con buffer ──

typedef struct { uint8_t* b; size_t n, cap; bool oom; } WBuf;

static void wb_raw(WBuf* w, const void* p, size_t n) {
    if (w->oom || !n) return;                           // (n = 0: wb_str(NULL); memcpy con NULL è indefinito anche per 0 byte)
    if (w->n + n > w->cap) {
        size_t nc = w->cap ? w->cap : 65536;
        while (nc < w->n + n) nc *= 2;
        uint8_t* nb = sv_try_realloc(w->b, nc);
        if (!nb) { w->oom = true; return; }
        w->b = nb;
        w->cap = nc;
    }
    memcpy(w->b + w->n, p, n);
    w->n += n;
}
static void wb_u8(WBuf* w, uint8_t v) { wb_raw(w, &v, 1); }
static void wb_u32(WBuf* w, uint32_t v) { uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; wb_raw(w, b, 4); }
static void wb_i32(WBuf* w, int32_t v) { wb_u32(w, (uint32_t)v); }
static void wb_u64(WBuf* w, uint64_t v) { wb_u32(w, (uint32_t)v); wb_u32(w, (uint32_t)(v >> 32)); }
static void wb_str(WBuf* w, const char* s) { size_t l = s ? strlen(s) : 0; wb_u32(w, (uint32_t)l); wb_raw(w, s, l); }

typedef struct { const uint8_t* b; size_t n, at; bool bad; } RBuf;

static void rb_raw(RBuf* r, void* p, size_t n) {
    if (r->bad || r->n - r->at < n) { r->bad = true; if (p && n) memset(p, 0, n); return; }
    if (!n) return;
    memcpy(p, r->b + r->at, n);
    r->at += n;
}
static uint8_t rb_u8(RBuf* r) { uint8_t v = 0; rb_raw(r, &v, 1); return v; }
static uint32_t rb_u32(RBuf* r) { uint8_t b[4]; rb_raw(r, b, 4); return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static int32_t rb_i32(RBuf* r) { return (int32_t)rb_u32(r); }
static uint64_t rb_u64(RBuf* r) { uint64_t lo = rb_u32(r); return lo | (uint64_t)rb_u32(r) << 32; }
// testo nel campo dst di dstn byte (troncato se più lungo: mai oltre il campo)
static void rb_str(RBuf* r, char* dst, size_t dstn) {
    uint32_t l = rb_u32(r);
    if (r->bad || r->n - r->at < l) { r->bad = true; if (dstn) dst[0] = '\0'; return; }
    size_t k = l < dstn ? l : dstn - 1;
    memcpy(dst, r->b + r->at, k);
    dst[k] = '\0';
    r->at += l;
}

static void w_table(WBuf* w, const TableSchema* t) {
    wb_str(w, t->name);
    wb_u32(w, (uint32_t)t->num_columns);
    for (int i = 0; i < t->num_columns; i++) {
        const Column* c = &t->columns[i];
        wb_str(w, c->name); wb_i32(w, (int32_t)c->type); wb_i32(w, c->size); wb_i32(w, c->decimal_prec);
        wb_u8(w, (uint8_t)((c->nullable ? 1 : 0) | (c->primary_key ? 2 : 0) | (c->auto_increment ? 4 : 0) |
                           (c->unique ? 8 : 0) | (c->has_default ? 16 : 0)));
        wb_str(w, c->default_val); wb_str(w, c->comment); wb_str(w, c->sqltype); wb_u8(w, c->flags);
    }
    wb_u32(w, (uint32_t)t->num_indexes);
    for (int i = 0; i < t->num_indexes; i++) {
        const Index* x = &t->indexes[i];
        wb_str(w, x->name); wb_str(w, x->col_name); wb_u8(w, x->unique ? 1 : 0); wb_str(w, x->type);
        wb_u32(w, x->root_page_id); wb_u8(w, x->ncols); wb_u8(w, (uint8_t)(x->fulltext | (x->invisible ? 0x80 : 0)));
        for (int k = 0; k < x->ncols && k < SV_MAX_KEY_COLS; k++) wb_str(w, x->cols[k]);   // v8: solo ncols (erano 8 fisse)
    }
    wb_u32(w, t->root_page_id); wb_u32(w, t->num_pages); wb_u64(w, t->num_rows); wb_str(w, t->comment);
    wb_u32(w, (uint32_t)t->num_constraints);
    for (int i = 0; i < t->num_constraints; i++) {
        const Constraint* k = &t->constraints[i];
        wb_str(w, k->name); wb_u8(w, k->kind); wb_u8(w, k->ncols); wb_u8(w, k->on_delete); wb_u8(w, k->on_update);
        uint8_t nk = k->ncols <= SV_MAX_KEY_COLS ? k->ncols : SV_MAX_KEY_COLS;   // v8: ncols posizioni e nomi
        wb_raw(w, k->cols, nk);
        wb_str(w, k->ref_table);
        for (int j = 0; j < nk; j++) wb_str(w, k->ref_cols[j]);
        wb_str(w, k->check);
    }
    wb_str(w, t->collation);
    wb_u64(w, t->auto_increment);
    wb_u32(w, (uint32_t)t->ntrees);                   // v7
    for (int i = 0; i < t->ntrees; i++) {
        wb_u32(w, t->tree_col[i]); wb_u8(w, t->tree_type[i]); wb_u8(w, t->tree_ci[i]);
        wb_u32(w, t->tree_root[i]); wb_u32(w, t->tree_tabroot[i]);
        wb_u8(w, t->tree_hasmax[i]); wb_u64(w, (uint64_t)t->tree_max[i]);
    }
    wb_u32(w, t->tail_page); wb_u32(w, t->tail_root);   // v8
}

// versione del formato che r_table sta leggendo (file del catalogo o record del log)
static uint32_t g_rd_ver = 7;

static bool r_table(RBuf* r, TableSchema* t) {
    rb_str(r, t->name, sizeof(t->name));
    uint32_t nc = rb_u32(r);
    if (r->bad || nc > SV_MAX_COLUMNS) return false;
    t->num_columns = 0;
    for (uint32_t i = 0; i < nc; i++) {
        Column* c = schema_add_column(t);
        if (!c) return false;
        rb_str(r, c->name, sizeof(c->name));
        c->type = (DataType)rb_i32(r); c->size = rb_i32(r); c->decimal_prec = rb_i32(r);
        uint8_t f = rb_u8(r);
        c->nullable = f & 1; c->primary_key = (f & 2) != 0; c->auto_increment = (f & 4) != 0; c->unique = (f & 8) != 0; c->has_default = (f & 16) != 0;
        rb_str(r, c->default_val, sizeof(c->default_val)); rb_str(r, c->comment, sizeof(c->comment));
        rb_str(r, c->sqltype, sizeof(c->sqltype)); c->flags = rb_u8(r);
    }
    uint32_t ni = rb_u32(r);
    if (r->bad || ni > SV_MAX_INDEXES || !reserve_indexes(t, (int)ni)) return false;
    t->num_indexes = (int)ni;
    for (uint32_t i = 0; i < ni; i++) {
        Index* x = &t->indexes[i];
        rb_str(r, x->name, sizeof(x->name)); rb_str(r, x->col_name, sizeof(x->col_name)); x->unique = rb_u8(r) != 0;
        rb_str(r, x->type, sizeof(x->type)); x->root_page_id = rb_u32(r); x->ncols = rb_u8(r); x->fulltext = rb_u8(r);
        x->invisible = g_rd_ver >= 10 && (x->fulltext & 0x80);
        if (g_rd_ver >= 10) x->fulltext &= 0x7f;
        if (x->ncols > SV_MAX_KEY_COLS) return false;
        memset(x->cols, 0, sizeof(x->cols));
        int nslot = g_rd_ver >= 8 ? x->ncols : SV_V5_KEY_COLS;          // fino alla v7: 8 nomi sempre
        for (int k = 0; k < nslot; k++) rb_str(r, x->cols[k], sizeof(x->cols[k]));
        if (g_rd_ver < 8 && x->ncols > SV_V5_KEY_COLS) return false;
    }
    t->root_page_id = rb_u32(r); t->num_pages = rb_u32(r); t->num_rows = rb_u64(r); rb_str(r, t->comment, sizeof(t->comment));
    uint32_t nk = rb_u32(r);
    if (r->bad || nk > SV_MAX_CONSTRAINTS || !reserve_constraints(t, (int)nk)) return false;
    t->num_constraints = (int)nk;
    for (uint32_t i = 0; i < nk; i++) {
        Constraint* k = &t->constraints[i];
        rb_str(r, k->name, sizeof(k->name)); k->kind = rb_u8(r); k->ncols = rb_u8(r); k->on_delete = rb_u8(r); k->on_update = rb_u8(r);
        if (k->ncols > SV_MAX_KEY_COLS || (g_rd_ver < 8 && k->ncols > SV_V5_KEY_COLS)) return false;
        int nslot = g_rd_ver >= 8 ? k->ncols : SV_V5_KEY_COLS;          // fino alla v7: 8 posizioni e 8 nomi sempre
        memset(k->cols, 0, sizeof(k->cols));
        memset(k->ref_cols, 0, sizeof(k->ref_cols));
        rb_raw(r, k->cols, (size_t)nslot);
        rb_str(r, k->ref_table, sizeof(k->ref_table));
        for (int j = 0; j < nslot; j++) rb_str(r, k->ref_cols[j], sizeof(k->ref_cols[j]));
        rb_str(r, k->check, sizeof(k->check));
    }
    rb_str(r, t->collation, sizeof(t->collation));
    t->auto_increment = rb_u64(r);
    t->ntrees = 0;
    if (g_rd_ver >= 7) {
        uint32_t nt = rb_u32(r);
        if (r->bad || nt > SV_MAX_TREES) return false;
        for (uint32_t i = 0; i < nt; i++) {
            uint32_t col = rb_u32(r);
            t->tree_type[i] = rb_u8(r); t->tree_ci[i] = rb_u8(r);
            t->tree_root[i] = rb_u32(r); t->tree_tabroot[i] = rb_u32(r);
            t->tree_hasmax[i] = rb_u8(r); t->tree_max[i] = (int64_t)rb_u64(r);
            if (col >= SV_MAX_COLUMNS) return false;
            t->tree_col[i] = (uint16_t)col;
        }
        t->ntrees = (int)nt;
    }
    t->tail_page = t->tail_root = 0;
    if (g_rd_ver >= 8) { t->tail_page = rb_u32(r); t->tail_root = rb_u32(r); }
    return !r->bad;
}

// viste, routine e trigger di un database (dopo le tabelle nel file; da soli nei record del log)
static void w_db_objs(WBuf* w, const Database* d) {
    wb_u32(w, (uint32_t)d->num_views);
    for (int i = 0; i < d->num_views; i++) { wb_str(w, d->views[i].name); wb_str(w, d->views[i].definition); }
    wb_u32(w, (uint32_t)d->num_routines);
    for (int i = 0; i < d->num_routines; i++) {
        const RoutineSchema* r = &d->routines[i];
        wb_str(w, r->name); wb_u8(w, r->is_function ? 1 : 0); wb_str(w, r->body); wb_str(w, r->return_type);
    }
    wb_u32(w, (uint32_t)d->num_triggers);
    for (int i = 0; i < d->num_triggers; i++) {
        const TriggerSchema* g = &d->triggers[i];
        wb_str(w, g->name); wb_str(w, g->table_name); wb_u8(w, g->before ? 1 : 0); wb_str(w, g->event); wb_str(w, g->body);
    }
    wb_u32(w, (uint32_t)d->num_events);                   // v9 (last_executed no: solo in memoria)
    for (int i = 0; i < d->num_events; i++) {
        const EventSchema* e = &d->events[i];
        wb_str(w, e->name); wb_str(w, e->definer); wb_str(w, e->body);
        wb_u64(w, (uint64_t)e->execute_at); wb_str(w, e->interval); wb_str(w, e->unit);
        wb_u64(w, (uint64_t)e->starts); wb_u64(w, (uint64_t)e->ends);
        wb_u8(w, e->status); wb_u8(w, e->preserve); wb_str(w, e->comment);
        wb_u64(w, (uint64_t)e->created); wb_u64(w, (uint64_t)e->altered);
    }
}

static void w_db(WBuf* w, const Database* d) {
    wb_str(w, d->name);
    wb_u32(w, (uint32_t)d->num_tables);
    for (int t = 0; t < d->num_tables; t++) w_table(w, d->tables[t]);
    w_db_objs(w, d);
}

static bool r_db_objs(RBuf* r, Database* d) {
    uint32_t nv = rb_u32(r);
    if (r->bad || nv > (1u << 20) || !grow((void**)&d->views, &d->cap_views, (int)nv, sizeof(ViewSchema))) return false;
    for (uint32_t i = 0; i < nv; i++) { rb_str(r, d->views[i].name, sizeof(d->views[i].name)); rb_str(r, d->views[i].definition, sizeof(d->views[i].definition)); }
    d->num_views = (int)nv;
    uint32_t nr = rb_u32(r);
    if (r->bad || nr > (1u << 20) || !grow((void**)&d->routines, &d->cap_routines, (int)nr, sizeof(RoutineSchema))) return false;
    for (uint32_t i = 0; i < nr; i++) {
        RoutineSchema* x = &d->routines[i];
        rb_str(r, x->name, sizeof(x->name)); x->is_function = rb_u8(r) != 0; rb_str(r, x->body, sizeof(x->body)); rb_str(r, x->return_type, sizeof(x->return_type));
    }
    d->num_routines = (int)nr;
    uint32_t ng = rb_u32(r);
    if (r->bad || ng > (1u << 20) || !grow((void**)&d->triggers, &d->cap_triggers, (int)ng, sizeof(TriggerSchema))) return false;
    for (uint32_t i = 0; i < ng; i++) {
        TriggerSchema* g = &d->triggers[i];
        rb_str(r, g->name, sizeof(g->name)); rb_str(r, g->table_name, sizeof(g->table_name)); g->before = rb_u8(r) != 0;
        rb_str(r, g->event, sizeof(g->event)); rb_str(r, g->body, sizeof(g->body));
    }
    d->num_triggers = (int)ng;
    if (g_rd_ver < 9) { d->num_events = 0; return !r->bad; }
    uint32_t ne = rb_u32(r);
    if (r->bad || ne > (1u << 20) || !grow((void**)&d->events, &d->cap_events, (int)ne, sizeof(EventSchema))) return false;
    for (uint32_t i = 0; i < ne; i++) {
        EventSchema* e = &d->events[i];
        int64_t keep = i < (uint32_t)d->num_events ? e->last_executed : 0;   // record del log: l'evento c'era già
        char keep_name[SV_MAX_NAME_LEN];
        sv_strlcpy(keep_name, sizeof(keep_name), i < (uint32_t)d->num_events ? e->name : "");
        memset(e, 0, sizeof(*e));
        rb_str(r, e->name, sizeof(e->name)); rb_str(r, e->definer, sizeof(e->definer)); rb_str(r, e->body, sizeof(e->body));
        e->execute_at = (int64_t)rb_u64(r); rb_str(r, e->interval, sizeof(e->interval)); rb_str(r, e->unit, sizeof(e->unit));
        e->starts = (int64_t)rb_u64(r); e->ends = (int64_t)rb_u64(r);
        e->status = rb_u8(r); e->preserve = rb_u8(r); rb_str(r, e->comment, sizeof(e->comment));
        e->created = (int64_t)rb_u64(r); e->altered = (int64_t)rb_u64(r);
        if (!strcmp(keep_name, e->name)) e->last_executed = keep;
    }
    d->num_events = (int)ne;
    return !r->bad;
}

static bool r_db(RBuf* r, Database* d) {
    rb_str(r, d->name, sizeof(d->name));
    uint32_t nt = rb_u32(r);
    if (r->bad || nt > SV_MAX_TABLES) return false;
    for (uint32_t t = 0; t < nt; t++) {
        TableSchema* ts = db_push_table(d, NULL);
        if (!ts || !r_table(r, ts)) return false;
    }
    return r_db_objs(r, d);
}

// file v6 già letto in memoria (dopo l'intestazione di 12 byte): i database
static bool load_v6(Catalog* c, const uint8_t* b, size_t n, int32_t ndb, int32_t cur, uint32_t next_page) {
    RBuf r = { b, n, 0, false };
    c->next_page_id = next_page;
    for (int32_t i = 0; i < ndb; i++) {
        Database* d = cat_push_db(c);
        if (!d || !r_db(&r, d)) return false;
        db_sane(d);
        for (int t = 0; t < d->num_tables; t++) if (!table_sane(d->tables[t])) return false;
    }
    c->current_db = (cur >= -1 && cur < ndb) ? cur : -1;
    return !r.bad && r.at == n;
}

Catalog* catalog_load(const char* path) {
    g_load_err[0] = '\0';
    int fd = sv_open(path, SV_O_RDONLY, 0);
    if (fd < 0) {
        // nessun catalogo: database nuovo, oppure un salvataggio interrotto fra la scrittura del file
        // temporaneo e la sostituzione (il temporaneo è completo: ha il suo fsync e il CRC)
        char tmp[1100];
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        int tf = sv_open(tmp, SV_O_RDONLY, 0);
        if (tf < 0) return catalog_create();
        sv_close(tf);
        Catalog* c = catalog_load(tmp);
        if (c && sv_replace_file(tmp, path) != 0) fprintf(stderr, "[SegVault] cannot rename %s\n", tmp);
        return c;
    }

    Catalog* c = catalog_create();
    if (!c) { sv_close(fd); snprintf(g_load_err, sizeof(g_load_err), "out of memory"); return NULL; }

    char magic[8];
    bool migrate_nullable = false, crc_ok = true;
    g_crc = 0;
    bool ok = read_all(fd, magic, sizeof(magic));
    if (ok && memcmp(magic, CAT_MAGIC, 8) == 0) {
        uint32_t version = 0, next_page = 1;
        int32_t ndb = 0, cur = -1;
        ok = read_all(fd, &version, 4);
        if (ok && version > CAT_VERSION) {            // mai riscritto da una versione che non lo capisce
            snprintf(g_load_err, sizeof(g_load_err), "the catalog was created by a newer SegVault (format %u, this version reads up to %u)",
                     version, CAT_VERSION);
            sv_close(fd);
            catalog_free(c);
            return NULL;
        }
        ok = ok && version >= 2u &&
             read_i32(fd, &ndb) && read_i32(fd, &cur) && read_all(fd, &next_page, 4) &&
             ndb >= 0 && ndb <= SV_MAX_DATABASES;
        if (ok && version >= 6u) {
            // il resto del file in memoria: database, poi la coda CRC1 (8 byte)
            int64_t end = sv_lseek(fd, 0, SEEK_END), here = 8 + 4 + 12;
            ok = end >= here + 8 && sv_lseek(fd, here, SEEK_SET) == here;
            size_t body = ok ? (size_t)(end - here - 8) : 0;
            uint8_t* b = ok ? sv_try_malloc(body ? body : 1) : NULL;
            ok = ok && b && (body == 0 || read_all(fd, b, body));
            uint32_t want = g_crc;
            uint8_t tail[8];
            if (ok && sv_read(fd, tail, 8) == 8 && !memcmp(tail, "CRC1", 4)) {
                uint32_t got;
                memcpy(&got, tail + 4, 4);
                crc_ok = got == want;
            } else if (ok) crc_ok = false;
            g_rd_ver = version;
            if (ok && crc_ok) ok = load_v6(c, b, body, ndb, cur, next_page);
            g_rd_ver = CAT_VERSION;
            free(b);
        } else if (ok) {
            migrate_nullable = version < 3u;
            c->next_page_id  = next_page;
            for (int d = 0; ok && d < ndb; d++) {
                Database* db = cat_push_db(c);
                int32_t nt, nv, nr, ntr;
                char dbname[SV_V5_NAME_LEN];
                ok = db && read_all(fd, dbname, sizeof(dbname)) &&
                     read_i32(fd, &nt) && read_i32(fd, &nv) && read_i32(fd, &nr) && read_i32(fd, &ntr) &&
                     nt >= 0 && nt <= 256 && nv >= 0 && nv <= 64 && nr >= 0 && nr <= 64 && ntr >= 0 && ntr <= 64;
                if (!ok) break;
                name_from_v5(db->name, dbname);
                if (version >= 5u) {
                    TableSchemaV5* old = sv_try_malloc(sizeof(TableSchemaV5));
                    ok = old != NULL;
                    for (int t = 0; ok && t < nt; t++) {
                        TableSchema* ts = db_push_table(db, NULL);
                        ok = ts && read_all(fd, old, sizeof(TableSchemaV5)) && table_from_v5(ts, old) && table_sane(ts);
                    }
                    free(old);
                } else {
                    TableSchemaV4* old = sv_try_calloc(1, sizeof(TableSchemaV4));
                    ok = old != NULL;
                    for (int t = 0; ok && t < nt; t++) {
                        memset(old, 0, sizeof(*old));
                        TableSchema* ts = db_push_table(db, NULL);
                        ok = ts && read_all(fd, old, version >= 4u ? sizeof(TableSchemaV4) : TABLE_V3_SIZE) && table_from_v4(ts, old);   // v3: senza vincoli
                    }
                    free(old);
                }
                ok = ok && grow((void**)&db->views, &db->cap_views, nv, sizeof(ViewSchema)) &&
                     grow((void**)&db->routines, &db->cap_routines, nr, sizeof(RoutineSchema)) &&
                     grow((void**)&db->triggers, &db->cap_triggers, ntr, sizeof(TriggerSchema));
                if (ok) {   // nomi di 64 byte su disco: un elemento alla volta
                    union { ViewSchemaV5 v; RoutineSchemaV5 r; TriggerSchemaV5 t; }* ov = sv_try_malloc(sizeof(*ov));
                    ok = ov != NULL;
                    for (int i = 0; ok && i < nv; i++)  if ((ok = read_all(fd, &ov->v, sizeof(ov->v)))) view_from_v5(&db->views[i], &ov->v);
                    for (int i = 0; ok && i < nr; i++)  if ((ok = read_all(fd, &ov->r, sizeof(ov->r)))) routine_from_v5(&db->routines[i], &ov->r);
                    for (int i = 0; ok && i < ntr; i++) if ((ok = read_all(fd, &ov->t, sizeof(ov->t)))) trigger_from_v5(&db->triggers[i], &ov->t);
                    free(ov);
                }
                if (ok) { db->num_views = nv; db->num_routines = nr; db->num_triggers = ntr; db_sane(db); }
            }
            if (ok) c->current_db = (cur >= -1 && cur < ndb) ? cur : -1;
            // coda: "CRC1" + CRC-32 di tutto quello che precede (assente nei file di prima della 1.3)
            if (ok) {
                uint32_t want = g_crc;
                uint8_t tail[8];
                long r = (long)sv_read(fd, tail, 8);
                if (r == 8 && !memcmp(tail, "CRC1", 4)) {
                    uint32_t got;
                    memcpy(&got, tail + 4, 4);
                    crc_ok = got == want;
                    uint8_t extra;
                    if (crc_ok && sv_read(fd, &extra, 1) > 0) crc_ok = false;     // byte dopo la coda
                } else if (r != 0) crc_ok = false;                                 // byte che non c'entrano
            }
        }
    } else if (ok) {
        // formato precedente: la struct Catalog intera (TableSchema senza vincoli)
        CatalogV1* old = sv_try_calloc(1, sizeof(CatalogV1));
        ok = old != NULL;
        if (ok) {
            memcpy(old, magic, sizeof(magic));
            ok = read_all(fd, (uint8_t*)old + sizeof(magic), sizeof(CatalogV1) - sizeof(magic)) &&
                 old->num_databases >= 0 && old->num_databases <= 64;
        }
        for (int d = 0; ok && d < old->num_databases; d++) {
            DatabaseV1* od = &old->databases[d];
            Database* nd = cat_push_db(c);
            if (!nd || od->num_tables < 0 || od->num_tables > 256 || od->num_views < 0 || od->num_views > 64 ||
                od->num_routines < 0 || od->num_routines > 64 || od->num_triggers < 0 || od->num_triggers > 64) { ok = false; break; }
            name_from_v5(nd->name, od->name);
            for (int t = 0; ok && t < od->num_tables; t++) {
                TableSchemaV4 tmp;
                memset(&tmp, 0, sizeof(tmp));
                memcpy(&tmp, od->tables[t].raw, TABLE_V3_SIZE);
                TableSchema* ts = db_push_table(nd, NULL);
                ok = ts && table_from_v4(ts, &tmp);
            }
            ok = ok && grow((void**)&nd->views, &nd->cap_views, od->num_views, sizeof(ViewSchema)) &&
                 grow((void**)&nd->routines, &nd->cap_routines, od->num_routines, sizeof(RoutineSchema)) &&
                 grow((void**)&nd->triggers, &nd->cap_triggers, od->num_triggers, sizeof(TriggerSchema));
            if (!ok) break;
            for (int i = 0; i < od->num_views; i++)    view_from_v5(&nd->views[i], &od->views[i]);
            for (int i = 0; i < od->num_routines; i++) routine_from_v5(&nd->routines[i], &od->routines[i]);
            for (int i = 0; i < od->num_triggers; i++) trigger_from_v5(&nd->triggers[i], &od->triggers[i]);
            nd->num_views = od->num_views; nd->num_routines = od->num_routines; nd->num_triggers = od->num_triggers;
            db_sane(nd);
        }
        if (ok) {
            c->current_db = old->current_db >= -1 && old->current_db < c->num_databases ? old->current_db : -1;
            c->next_page_id = old->next_page_id;
        }
        free(old);
        migrate_nullable = true;
    }
    sv_close(fd);

    // fino alla v2 "nullable" restava sempre false (NOT NULL non era applicato): ogni colonna
    // ammette NULL tranne la chiave primaria, come si comportava il database in pratica
    if (ok && migrate_nullable) {
        for (int d = 0; d < c->num_databases; d++)
            for (int t = 0; t < c->databases[d].num_tables; t++) {
                TableSchema* ts = c->databases[d].tables[t];
                for (int k = 0; k < ts->num_columns; k++) ts->columns[k].nullable = !ts->columns[k].primary_key;
            }
    }

    // Un catalogo illeggibile non diventa mai uno vuoto: il prossimo salvataggio cancellerebbe ogni
    // database (le pagine sono ancora in segvault.db). Il motore non parte e il file resta com'è.
    if (!ok || !crc_ok) {
        snprintf(g_load_err, sizeof(g_load_err), "the catalog %.150s is %s: it was left unchanged (restore it from a backup, "
                 "or move it away to start with an empty catalog)", path, !ok ? "unreadable or truncated" : "damaged (checksum mismatch)");
        catalog_free(c);
        return NULL;
    }
    return c;
}

static uint8_t* catalog_serialize(const Catalog* c, size_t* out_n) {
    WBuf w = { NULL, 0, 0, false };
    uint32_t version = CAT_VERSION, next_page = c->next_page_id;
    wb_raw(&w, CAT_MAGIC, 8);
    wb_u32(&w, version);
    wb_i32(&w, c->num_databases);
    wb_i32(&w, c->current_db);
    wb_u32(&w, next_page);
    for (int d = 0; d < c->num_databases; d++) w_db(&w, &c->databases[d]);
    uint32_t crc = crc32_upd(0, w.b, w.n);
    wb_raw(&w, "CRC1", 4);
    wb_u32(&w, crc);
    if (w.oom) { free(w.b); return NULL; }
    *out_n = w.n;
    return w.b;
}

int catalog_save(Catalog* c, const char* path) {
    if (!c || !path) return SV_ERR;
    size_t n = 0;
    uint8_t* b = catalog_serialize(c, &n);
    if (!b) return SV_ERR;
    // scrittura su file temporaneo e sostituzione: un errore a metà non rovina il catalogo esistente
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = sv_open(tmp, SV_O_WRONLY | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (fd < 0) { free(b); return SV_IO_ERROR; }
    bool ok = sv_write_full(fd, b, n);
    free(b);
    if (ok) ok = sv_fsync(fd) == 0;
    sv_close(fd);
    if (!ok) { remove(tmp); return SV_IO_ERROR; }
    if (sv_replace_file(tmp, path) != 0) { remove(tmp); return SV_IO_ERROR; }
    return SV_OK;
}

// ── modifiche del catalogo nel log (P1.11) ───────────────────────
// Record: [versione 1] poi operazioni [tipo 1 byte][lunghezza 4][dati]:
//   CD_HDR   next_page_id, numero di database, i loro nomi (in ordine)
//   CD_DB    nome del database, numero di tabelle, i loro nomi (in ordine), viste / routine / trigger
//   CD_TABLE nome del database, poi la tabella intera come nel file (w_table)
// Si applicano in quest'ordine: CD_HDR crea / elimina database, CD_DB crea (vuote) / elimina tabelle e sostituisce
// viste, routine e trigger, CD_TABLE riempie la tabella con quel nome. Ogni operazione porta lo stato intero
// dell'oggetto, non un cambiamento: rifarle due volte (log non ancora accorciato dopo un checkpoint) dà lo stesso
// catalogo.
#define CD_VERSION 5      // 5: indici INVISIBLE (v10); 4: eventi (v9); 3: tabelle nel formato v8; 2 (v7) e 1 (SegVault 1.4.0-1.4.2, v6) si leggono ancora
#define CD_HDR     1
#define CD_DB      2
#define CD_TABLE   3

// impronta a 64 bit, 8 byte per passo (si calcola su ogni tabella a ogni DDL: FNV byte per byte era il 70 % del
// tempo di 1 000 CREATE TABLE). Serve solo a vedere se un oggetto è cambiato
static uint64_t fnv64(const uint8_t* b, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ (uint64_t)n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, b + i, 8);
        h = (h ^ v) * 0xff51afd7ed558ccdULL;
        h ^= h >> 32;
    }
    uint64_t v = 0;
    memcpy(&v, b + i, n - i);
    h = (h ^ v) * 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 29;
    return h ? h : 1;                                  // 0 = "mai registrato"
}

static void cd_op(WBuf* out, uint8_t kind, const WBuf* body) {
    if (!out) return;
    wb_u8(out, kind);
    wb_u32(out, (uint32_t)body->n);
    wb_raw(out, body->b, body->n);
}

// confronta ogni oggetto con la sua impronta; out != NULL: scrive le operazioni di quelli cambiati
static bool cd_scan(Catalog* c, WBuf* out) {
    WBuf t = { NULL, 0, 0, false };
    t.n = 0;
    wb_u32(&t, c->next_page_id);
    wb_u32(&t, (uint32_t)c->num_databases);
    for (int d = 0; d < c->num_databases; d++) wb_str(&t, c->databases[d].name);
    uint64_t h = t.oom ? 0 : fnv64(t.b, t.n);
    if (h != c->logsig) { cd_op(out, CD_HDR, &t); c->logsig = h; }
    for (int d = 0; d < c->num_databases && !t.oom; d++) {
        Database* db = &c->databases[d];
        t.n = 0;
        wb_str(&t, db->name);
        wb_u32(&t, (uint32_t)db->num_tables);
        for (int i = 0; i < db->num_tables; i++) wb_str(&t, db->tables[i]->name);
        w_db_objs(&t, db);
        h = t.oom ? 0 : fnv64(t.b, t.n);
        if (h != db->logsig) { cd_op(out, CD_DB, &t); db->logsig = h; }
        for (int i = 0; i < db->num_tables && !t.oom; i++) {
            TableSchema* ts = db->tables[i];
            t.n = 0;
            wb_str(&t, db->name);
            size_t at = t.n;
            w_table(&t, ts);
            h = t.oom ? 0 : fnv64(t.b + at, t.n - at);
            if (h != ts->logsig) { cd_op(out, CD_TABLE, &t); ts->logsig = h; }
        }
    }
    bool ok = !t.oom && !(out && out->oom);
    free(t.b);
    return ok;
}

uint8_t* catalog_delta(Catalog* c, size_t* n) {
    *n = 0;
    if (!c) return NULL;
    WBuf out = { NULL, 0, 0, false };
    wb_u8(&out, CD_VERSION);
    if (!cd_scan(c, &out)) { free(out.b); *n = 1; return NULL; }
    if (out.n <= 1) { free(out.b); return NULL; }
    *n = out.n;
    return out.b;
}

void catalog_mark_logged(Catalog* c) { if (c) cd_scan(c, NULL); }

static Database* cd_find_db(Catalog* c, const char* name) {
    for (int i = 0; i < c->num_databases; i++) if (!strcmp(c->databases[i].name, name)) return &c->databases[i];
    return NULL;
}

static bool cd_apply_hdr(Catalog* c, RBuf* r) {
    uint32_t next_page = rb_u32(r), nd = rb_u32(r);
    if (r->bad || nd > SV_MAX_DATABASES) return false;
    Database* nv = sv_try_calloc(nd ? nd : 1, sizeof(Database));
    bool* used = sv_try_calloc((size_t)c->num_databases + 1, 1);
    if (!nv || !used) { free(nv); free(used); return false; }
    char cur[SV_MAX_NAME_LEN] = "";
    if (c->current_db >= 0 && c->current_db < c->num_databases) sv_strlcpy(cur, sizeof(cur), c->databases[c->current_db].name);
    bool ok = true;
    for (uint32_t i = 0; i < nd && ok; i++) {
        char name[SV_MAX_NAME_LEN];
        rb_str(r, name, sizeof(name));
        if (r->bad) { ok = false; break; }
        int at = -1;
        for (int k = 0; k < c->num_databases; k++) if (!used[k] && !strcmp(c->databases[k].name, name)) { at = k; break; }
        if (at >= 0) { nv[i] = c->databases[at]; used[at] = true; }
        else sv_strlcpy(nv[i].name, sizeof(nv[i].name), name);
    }
    if (!ok) {                                       // niente toccato: le nuove sono vuote, le vecchie restano
        free(nv); free(used);
        return false;
    }
    for (int k = 0; k < c->num_databases; k++) if (!used[k]) db_clear(&c->databases[k]);
    free(c->databases);
    free(used);
    c->databases = nv;
    c->num_databases = c->cap_databases = (int)nd;
    if (!nd) { c->cap_databases = 1; }
    c->current_db = -1;
    for (uint32_t i = 0; i < nd; i++) if (cur[0] && !strcmp(nv[i].name, cur)) c->current_db = (int)i;
    c->next_page_id = next_page;
    return true;
}

static bool cd_apply_db(Catalog* c, RBuf* r) {
    char name[SV_MAX_NAME_LEN];
    rb_str(r, name, sizeof(name));
    Database* d = cd_find_db(c, name);
    uint32_t nt = rb_u32(r);
    if (r->bad || !d || nt > SV_MAX_TABLES) return false;
    TableSchema** nv = sv_try_calloc(nt ? nt : 1, sizeof(TableSchema*));
    bool* used = sv_try_calloc((size_t)d->num_tables + 1, 1);
    bool ok = nv && used;
    for (uint32_t i = 0; i < nt && ok; i++) {
        char tn[SV_MAX_NAME_LEN];
        rb_str(r, tn, sizeof(tn));
        if (r->bad) { ok = false; break; }
        int at = -1;
        for (int k = 0; k < d->num_tables; k++) if (!used[k] && !strcmp(d->tables[k]->name, tn)) { at = k; break; }
        if (at >= 0) { nv[i] = d->tables[at]; used[at] = true; }
        else if ((nv[i] = table_alloc()) != NULL) sv_strlcpy(nv[i]->name, sizeof(nv[i]->name), tn);
        else ok = false;
    }
    if (!ok) {
        if (nv && used) for (uint32_t i = 0; i < nt; i++) {          // via solo quelle create qui
            bool mine = nv[i] != NULL;
            for (int k = 0; mine && k < d->num_tables; k++) if (d->tables[k] == nv[i]) mine = false;
            if (mine) table_free(nv[i]);
        }
        free(nv); free(used);
        return false;
    }
    for (int k = 0; k < d->num_tables; k++) if (!used[k]) table_free(d->tables[k]);
    free(d->tables);
    free(used);
    d->tables = nv;
    d->num_tables = (int)nt;
    d->cap_tables = nt ? (int)nt : 0;
    if (!nt) { free(nv); d->tables = NULL; }
    if (!r_db_objs(r, d)) return false;
    db_sane(d);
    return true;
}

static bool cd_apply_table(Catalog* c, RBuf* r) {
    char name[SV_MAX_NAME_LEN];
    rb_str(r, name, sizeof(name));
    Database* d = cd_find_db(c, name);
    if (r->bad || !d) return false;
    TableSchema* t = table_alloc();
    if (!t) return false;
    if (!r_table(r, t) || !table_sane(t)) { table_free(t); return false; }
    for (int k = 0; k < d->num_tables; k++)
        if (!strcmp(d->tables[k]->name, t->name)) { table_free(d->tables[k]); d->tables[k] = t; return true; }
    if (!grow((void**)&d->tables, &d->cap_tables, d->num_tables + 1, sizeof(TableSchema*))) { table_free(t); return false; }
    d->tables[d->num_tables++] = t;
    return true;
}

bool catalog_apply_delta(Catalog* c, const uint8_t* b, size_t n) {
    if (!c || !b || n < 1) return false;
    RBuf r = { b, n, 0, false };
    uint8_t ver = rb_u8(&r);
    if (ver < 1 || ver > CD_VERSION) return false;
    g_rd_ver = ver == 1 ? 6 : ver == 2 ? 7 : ver == 3 ? 8 : ver == 4 ? 9 : CAT_VERSION;
    while (!r.bad && r.at < n) {
        uint8_t kind = rb_u8(&r);
        uint32_t len = rb_u32(&r);
        if (r.bad || n - r.at < len) { g_rd_ver = CAT_VERSION; return false; }
        RBuf s = { b + r.at, len, 0, false };
        r.at += len;
        bool ok = kind == CD_HDR ? cd_apply_hdr(c, &s) : kind == CD_DB ? cd_apply_db(c, &s)
                : kind == CD_TABLE ? cd_apply_table(c, &s) : false;
        if (!ok || s.bad) { g_rd_ver = CAT_VERSION; return false; }
    }
    g_rd_ver = CAT_VERSION;
    return !r.bad;
}

Database* catalog_get_db(Catalog* c, const char* name) {
    if (!c || !name) return NULL;
    for (int i = 0; i < c->num_databases; i++)
        if (strcasecmp(c->databases[i].name, name) == 0)
            return &c->databases[i];
    return NULL;
}

int catalog_add_db(Catalog* c, const char* name) {
    if (!c || !name) return SV_ERR;
    if (!sv_name_ok(name)) return SV_BAD_NAME;
    if (c->num_databases >= SV_MAX_DATABASES) return SV_FULL;
    if (catalog_get_db(c, name)) return SV_DUPLICATE;
    Database* db = cat_push_db(c);
    if (!db) return SV_FULL;
    strncpy(db->name, name, SV_MAX_NAME_LEN - 1);
    if (c->current_db == -1) c->current_db = c->num_databases - 1;
    return SV_OK;
}

int catalog_drop_db(Catalog* c, const char* name) {
    if (!c || !name) return SV_ERR;
    for (int i = 0; i < c->num_databases; i++) {
        if (strcasecmp(c->databases[i].name, name) == 0) {
            if (c->current_db == i) c->current_db = -1;
            else if (c->current_db > i) c->current_db--;
            db_clear(&c->databases[i]);
            memmove(&c->databases[i], &c->databases[i + 1],
                    (size_t)(c->num_databases - i - 1) * sizeof(Database));
            c->num_databases--;
            return SV_OK;
        }
    }
    return SV_NOT_FOUND;
}

static const char* const SYS_SCHEMAS[] = { "information_schema", "performance_schema", "sys", "mysql" };

int catalog_sys_schema(const char* name) {
    for (int i = 0; name && i < 4; i++) if (!strcasecmp(name, SYS_SCHEMAS[i])) return i + 1;
    return 0;
}

const char* catalog_sys_schema_name(int id) { return id >= 1 && id <= 4 ? SYS_SCHEMAS[id - 1] : NULL; }

int catalog_use_db(Catalog* c, const char* name) {
    if (!c || !name) return SV_ERR;
    int sys = catalog_sys_schema(name);
    if (sys == 1) { c->current_db = CATALOG_DB_INFOSCHEMA; return SV_OK; }
    for (int i = 0; i < c->num_databases; i++)       // un database vero chiamato mysql/sys vince su quello virtuale
        if (strcasecmp(c->databases[i].name, name) == 0) {
            c->current_db = i;
            return SV_OK;
        }
    if (sys) { c->current_db = CATALOG_DB_SYS(sys); return SV_OK; }
    return SV_NOT_FOUND;
}

// database corrente di questo thread (letture in parallelo: ognuna il suo); -2 = quello del catalogo
static _Thread_local int g_thread_db = -2;

void catalog_set_thread_db(int index) { g_thread_db = index; }
int  catalog_get_thread_db(void) { return g_thread_db; }

int catalog_current_index(Catalog* c) { return g_thread_db != -2 ? g_thread_db : c ? c->current_db : -1; }

Database* catalog_current_db(Catalog* c) {
    int i = g_thread_db != -2 ? g_thread_db : c ? c->current_db : -1;
    if (!c || i < 0 || i >= c->num_databases)
        return NULL;
    return &c->databases[i];
}

TableSchema* catalog_get_table(Catalog* c, const char* db, const char* table) {
    if (!c || !db || !table) return NULL;
    Database* d = catalog_get_db(c, db);
    if (!d) return NULL;
    for (int i = 0; i < d->num_tables; i++)
        if (strcasecmp(d->tables[i]->name, table) == 0)
            return d->tables[i];
    return NULL;
}

int catalog_add_table(Catalog* c, const char* db, TableSchema* schema) {
    if (!c || !db || !schema) return SV_ERR;
    Database* d = catalog_get_db(c, db);
    if (!d) return SV_NOT_FOUND;
    if (d->num_tables >= SV_MAX_TABLES) return SV_FULL;
    if (catalog_get_table(c, db, schema->name)) return SV_DUPLICATE;
    if (catalog_get_view(c, db, schema->name)) return SV_DUPLICATE;   // stesso nome di una vista
    if (!sv_name_ok(schema->name)) return SV_BAD_NAME;
    for (int i = 0; i < schema->num_columns; i++) if (!sv_name_ok(schema->columns[i].name)) return SV_BAD_NAME;
    for (int i = 0; i < schema->num_indexes; i++) if (!sv_name_ok_opt(schema->indexes[i].name)) return SV_BAD_NAME;
    for (int i = 0; i < schema->num_constraints; i++) if (!sv_name_ok_opt(schema->constraints[i].name)) return SV_BAD_NAME;

    schema->root_page_id = c->next_page_id++;
    return db_push_table(d, schema) ? SV_OK : SV_FULL;
}

int catalog_drop_table(Catalog* c, const char* db, const char* table) {
    if (!c || !db || !table) return SV_ERR;
    Database* d = catalog_get_db(c, db);
    if (!d) return SV_NOT_FOUND;
    for (int i = 0; i < d->num_tables; i++) {
        if (strcasecmp(d->tables[i]->name, table) == 0) {
            table_free(d->tables[i]);
            memmove(&d->tables[i], &d->tables[i + 1], (size_t)(d->num_tables - i - 1) * sizeof(TableSchema*));
            d->num_tables--;
            return SV_OK;
        }
    }
    return SV_NOT_FOUND;
}

ViewSchema* catalog_get_view(Catalog* c, const char* db, const char* name) {
    if (!c || !db || !name) return NULL;
    Database* d = catalog_get_db(c, db);
    if (!d) return NULL;
    for (int i = 0; i < d->num_views; i++)
        if (strcasecmp(d->views[i].name, name) == 0)
            return &d->views[i];
    return NULL;
}

int catalog_add_view(Catalog* c, const char* db, ViewSchema* schema) {
    if (!c || !db || !schema) return SV_ERR;
    Database* d = catalog_get_db(c, db);
    if (!d) return SV_NOT_FOUND;
    if (catalog_get_view(c, db, schema->name)) return SV_DUPLICATE;
    if (catalog_get_table(c, db, schema->name)) return SV_DUPLICATE;  // stesso nome di una tabella
    if (!sv_name_ok(schema->name)) return SV_BAD_NAME;
    if (!grow((void**)&d->views, &d->cap_views, d->num_views + 1, sizeof(ViewSchema))) return SV_FULL;
    d->views[d->num_views++] = *schema;
    return SV_OK;
}

int catalog_drop_view(Catalog* c, const char* db, const char* name) {
    if (!c || !db || !name) return SV_ERR;
    Database* d = catalog_get_db(c, db);
    if (!d) return SV_NOT_FOUND;
    for (int i = 0; i < d->num_views; i++) {
        if (strcasecmp(d->views[i].name, name) == 0) {
            memmove(&d->views[i], &d->views[i + 1],
                    (size_t)(d->num_views - i - 1) * sizeof(ViewSchema));
            d->num_views--;
            return SV_OK;
        }
    }
    return SV_NOT_FOUND;
}

int catalog_add_index(Catalog* c, const char* db, const char* table, Index* idx) {
    if (!c || !db || !table || !idx) return SV_ERR;
    Database* d = catalog_get_db(c, db);
    if (!d) return SV_NOT_FOUND;
    TableSchema* t = catalog_get_table(c, db, table);
    if (!t) return SV_NOT_FOUND;
    if (t->num_indexes >= SV_MAX_INDEXES) return SV_FULL;
    if (!sv_name_ok_opt(idx->name)) return SV_BAD_NAME;
    Index* slot = schema_add_index(t);
    if (!slot) return SV_FULL;
    *slot = *idx;
    return SV_OK;
}

int catalog_get_col_index(TableSchema* t, const char* col_name) {
    if (!t || !col_name) return -1;
    for (int i = 0; i < t->num_columns; i++)
        if (strcasecmp(t->columns[i].name, col_name) == 0)
            return i;
    return -1;
}
