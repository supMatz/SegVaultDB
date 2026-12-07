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

EngineState* engine_state_default(void);
EngineState* engine_state_init(void);
void engine_state_free(EngineState* st);

#endif
