#include "storage/engine_state.h"
#include <stdlib.h>
#include <pthread.h>
#include <string.h>

EngineState* sv_engine_default = NULL;
static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;

EngineState* engine_state_init(void) {
    EngineState* st = (EngineState*)malloc(sizeof(EngineState));
    if (!st) return NULL;
    memset(st, 0, sizeof(EngineState));
    sv_rw_init(&st->big_lock);
    st->initialized = true;
    return st;
}

EngineState* engine_state_default_slow(void) {
    pthread_mutex_lock(&g_state_mutex);
    EngineState* s = sv_engine_default;
    if (!s) {
        s = engine_state_init();
        __atomic_store_n(&sv_engine_default, s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_state_mutex);
    return s;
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
