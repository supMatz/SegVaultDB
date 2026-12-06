#include <assert.h>
#include <stdio.h>
#include "storage/engine_state.h"

int main(void) {
    EngineState* st = engine_state_default();
    assert(st != NULL);
    assert(st->initialized == true);

    EngineState* custom = engine_state_init();
    assert(custom != NULL);
    assert(custom->initialized == true);
    engine_state_free(custom);

    printf("OK: engine state test passed\n");
    return 0;
}
