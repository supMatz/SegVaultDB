#ifndef ENGINE_STATE_H
#define ENGINE_STATE_H

#include <stdbool.h>

typedef struct EngineState {
    void* buffer_pool;
    void* catalog;
    void* tx_table;
    bool  initialized;
} EngineState;

EngineState* engine_state_default(void);
EngineState* engine_state_init(void);
void engine_state_free(EngineState* st);

#endif
