# CR-M5 Engine State Struct Refactoring Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Group global engine state variables into an explicit `EngineState` structure, enabling modular engine initialization and laying the groundwork for multi-writer support (P1.23).

**Architecture:** Create an `EngineState` struct containing buffer pool reference, catalog state, transaction table, and active locks. Provide a default global instance `engine_state_default()` for backward compatibility with existing single-instance code and tests, while allowing modular creation.

**Tech Stack:** C11, standard library, SegVaultDB storage & transaction engines.

**Spec:** `docs/superpowers/specs/2026-12-07-crm5-engine-state-design.md`

## Global Constraints
- C11 standard, no forbidden libraries.
- Zero regression on existing test suites (`make test`).
- No co-author trailers in git commits.

## Review Focus
1. **Thread safety / Reentrancy**: Ensure `engine_state_default()` is thread-safe or properly initialized via mutex/once.
2. **Global state fallback**: Verify existing tests calling `db_init()` or executing SQL directly continue to work without modification.
3. **Memory leaks**: Ensure `EngineState` allocation and cleanup are clean on engine shutdown.
4. **Initialization order**: Verify catalog, buffer pool, and transaction manager are correctly initialized within `EngineState`.
5. **Compilation warnings**: Ensure no new compiler warnings (`-Wall -Wextra -Wshadow`).

---

### Task 1: Define `EngineState` structure and default instance

**Files:**
- Create: `src/storage/engine_state.h`, `src/storage/engine_state.c`
- Modify: `include/common.h` or relevant headers
- Test: `tests/test_engine_state.c`

**Interfaces:**
- Consumes: Existing buffer pool, catalog, and transaction structures.
- Produces: `EngineState` struct, `engine_state_default()`, `engine_state_init()`, `engine_state_free()`.

- [ ] **Step 1: Write test for `EngineState` initialization and default instance**

```c
#include <assert.h>
#include "storage/engine_state.h"

int main(void) {
    EngineState* st = engine_state_default();
    assert(st != NULL);
    
    EngineState* custom = engine_state_init();
    assert(custom != NULL);
    engine_state_free(custom);
    
    printf("OK: engine state test passed\n");
    return 0;
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: `gcc -std=c11 -I. -Iinclude -Isrc tests/test_engine_state.c src/storage/engine_state.c -o test_engine_state && ./test_engine_state`
Expected: FAIL (file or functions not defined)

- [ ] **Step 3: Implement `EngineState` in `src/storage/engine_state.h` and `src/storage/engine_state.c`**

```c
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
```

- [ ] **Step 4: Run test to verify it passes**

Run: `gcc -std=c11 -I. -Iinclude -Isrc tests/test_engine_state.c src/storage/engine_state.c -o test_engine_state && ./test_engine_state`
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add src/storage/engine_state.h src/storage/engine_state.c tests/test_engine_state.c
git commit -m "feat: add EngineState struct and default instance for CR-M5"
```
