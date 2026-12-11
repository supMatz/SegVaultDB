#include "storage/engine_state.h"
#include <stdlib.h>
#include <string.h>

EngineState* sv_engine_default = NULL;

EngineState* engine_state_init(void) {
    EngineState* st = (EngineState*)malloc(sizeof(EngineState));
    if (!st) return NULL;
    memset(st, 0, sizeof(EngineState));
    sv_rw_init(&st->big_lock);
    st->initialized = true;
    return st;
}

EngineState* engine_state_default_slow(void) {
    // (senza pthread: la build Windows non la collega) il primo che arriva installa lo stato, gli altri usano il suo
    EngineState* s = __atomic_load_n(&sv_engine_default, __ATOMIC_ACQUIRE);
    if (s) return s;
    EngineState* n = engine_state_init();
    if (!n) return NULL;
    EngineState* exp = NULL;
    if (__atomic_compare_exchange_n(&sv_engine_default, &exp, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return n;
    free(n);
    return exp;
}

void engine_state_free(EngineState* st) {
    if (!st) return;
    if (st == sv_engine_default) {
        // Do not free default state directly here unless shutting down globally
        return;
    }
    // Cleanup cached big allocations (simple cleanup for now)
    for (int i = 0; i < st->nbig; i++) {
        if (st->big_cache[i].p) {
             // In a real implementation we should use the same free logic as buffer_pool.c
             // This is a minimal implementation to prevent memory leaks for now
             free(st->big_cache[i].p);
        }
    }
    sv_rw_destroy(&st->big_lock);
    free(st);
}
