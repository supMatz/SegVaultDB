#ifndef ENGINE_STATE_H
#define ENGINE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include "../platform_lock.h"
#include "../catalog/schema.h"
#include "../tx/transaction.h"

#define BIG_KEEP 64

typedef struct BigEntry {
    void* p;
    size_t n;
} BigEntry;

struct BufferPool;

typedef struct EngineState {
    struct BufferPool* buffer_pool;
    Catalog*           catalog;
    TxManager*         txm;
    void*              tx_table;
    bool               initialized;

    // Buffer pool cache / allocation globals
    BigEntry big_cache[BIG_KEEP];
    int nbig;
    SvRwLock big_lock;
    unsigned long synced_writes;
    bool synced_once;
} EngineState;

// lo stato predefinito si crea una volta sola; dopo la si legge senza lock (è chiamata più volte per ogni query:
// un mutex qui serializzava i lettori concorrenti, readers_16 da 2,6 M a 0,8 M op/s)
extern EngineState* sv_engine_default;
EngineState* engine_state_default_slow(void);
static inline EngineState* engine_state_default(void) {
    EngineState* s = __atomic_load_n(&sv_engine_default, __ATOMIC_ACQUIRE);
    return s ? s : engine_state_default_slow();
}
EngineState* engine_state_init(void);
void engine_state_free(EngineState* st);

#endif
