/*
SCOPO: esportazione della griglia: le righe visualizzate (filtro e ordinamento compresi) di una TableView passate a
       export_rows / export_rows_bin di src/app/result_export.h (CR-M11: la logica non dipende dalla finestra).
*/
#ifndef VIEW_EXPORT_H
#define VIEW_EXPORT_H

#include "table_view.h"
#include "../app/result_export.h"
#include <stdlib.h>

// ordine delle righe visibili (malloc'd) o NULL se la griglia non mostra un risultato; *nr = righe
static inline int* view_export_order(const TableView* tv, int* nr) {
    *nr = 0;
    if (!tv || !tv->result || tv->result->num_cols <= 0 || tv->msg_kind != TABLE_MSG_NONE) return NULL;
    int n = table_view_row_count(tv);
    int* order = malloc(sizeof(int) * (size_t)(n ? n : 1));
    if (!order) return NULL;
    for (int i = 0; i < n; i++) order[i] = table_view_source_row(tv, i);
    *nr = n;
    return order;
}

static inline char* export_result(const TableView* tv, ExportFormat f, const ExportOptions* opt) {
    int nr;
    int* order = view_export_order(tv, &nr);
    char* t = order ? export_rows(tv->result, order, nr, f, opt) : NULL;
    free(order);
    return t;
}

static inline unsigned char* export_result_bin(const TableView* tv, ExportFormat f, const ExportOptions* opt, const char* title, size_t* len) {
    int nr;
    int* order = view_export_order(tv, &nr);
    unsigned char* b = order ? export_rows_bin(tv->result, order, nr, f, opt, title, len) : NULL;
    free(order);
    return b;
}

#endif
