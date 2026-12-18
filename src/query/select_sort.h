/*
SCOPO: ordinamento esterno delle righe di una SELECT in streaming (select_sort.c).
*/
#ifndef SV_SELECT_SORT_H
#define SV_SELECT_SORT_H
#include "exec_int.h"

typedef struct XSort XSort;
// righe di nout colonne seguite da nkeys chiavi; desc e nulls (come order_desc / order_nulls) restano di chi chiama
XSort*      xsort_new(int nout, int nkeys, const bool* desc, const char* nulls);
void        xsort_keep_keys(XSort* s);                 // xsort_next dà anche le chiavi (ncols = nout + nkeys)
bool        xsort_add(XSort* s, ORows* blk);          // sposta le righe del blocco (ncols = nout + nkeys)
bool        xsort_finish(XSort* s);
int         xsort_next(XSort* s, ORows* out, int max);  // fino a max righe di nout colonne (o con le chiavi), -1 = errore
const char* xsort_error(const XSort* s);
void        xsort_free(XSort* s);
void        xsort_set_budget(size_t bytes);                    // test: byte di un run in memoria (0 = predefinito)
#endif
