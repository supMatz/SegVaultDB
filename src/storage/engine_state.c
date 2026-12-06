#include "storage/engine_state.h"
#include <stdlib.h>
#include <pthread.h>

static EngineState* g_default_state = NULL;
static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;

EngineState* engine_state_init(void) {
    EngineState* st = (EngineState*)malloc(sizeof(EngineState));
    if (!st) return NULL;
    st->buffer_pool = NULL;
    st->catalog = NULL;
    st->tx_table = NULL;
    st->initialized = true;
    return st;
}

EngineState* engine_state_default(void) {
    pthread_mutex_lock(&g_state_mutex);
    if (!g_default_state) {
        g_default_state = engine_state_init();
    }
    pthread_mutex_unlock(&g_state_mutex);
    return g_default_state;
}

void engine_state_free(EngineState* st) {
    if (!st) return;
    if (st == g_default_state) {
        // Do not free default state directly here unless shutting down globally
        return;
    }
    free(st);
}
