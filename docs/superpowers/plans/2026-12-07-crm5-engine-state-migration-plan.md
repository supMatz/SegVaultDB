# CR-M5 Engine State Migration Implementation Plan

**Goal:** Incrementally migrate global variables into `EngineState` structure, starting with Storage/Buffer Pool subsystems.

**Architecture:** We will group globals by module. For this first migration task, we focus on Buffer Pool and core storage globals.

**Tech Stack:** C11, standard library, SegVaultDB storage & transaction engines.

**Spec:** `docs/superpowers/specs/2026-12-07-crm5-engine-state-migration-design.md`

## Global Constraints
- C11 standard, no forbidden libraries.
- Zero regression on existing test suites (`make test`).
- No co-author trailers in git commits.

## Review Focus
1. **Consistency**: Ensure all modules reference the same `EngineState` instance.
2. **Initialization**: Ensure migrated variables are correctly initialized.
3. **Memory leaks**: Ensure no leaks during `EngineState` lifetime or re-initialization.

---

### Task 1: Migrate Buffer Pool Globals

**Files:**
- Modify: `src/storage/engine_state.h`, `src/storage/engine_state.c`, `src/storage/buffer_pool.c`, `src/bridge/db_api.c`
- Test: `tests/test_buffer_pool.c`

**Interfaces:**
- Consumes: `EngineState*` from `engine_state_default()`.
- Produces: Updated `EngineState` with buffer pool fields; removed/refactored globals in `buffer_pool.c`.

- [ ] **Step 1: Identify buffer pool global variables**
  Scan `src/storage/buffer_pool.c` and `src/bridge/db_int.h` for globals related to buffer pool.

- [ ] **Step 2: Update `EngineState` struct**
  Add relevant buffer pool state to `src/storage/engine_state.h`.

- [ ] **Step 3: Refactor globals in `src/storage/buffer_pool.c` to use `EngineState`**
  Modify functions to use `EngineState*` or `engine_state_default()`.

- [ ] **Step 4: Verify with `make test`**
  Ensure all tests still pass.

- [ ] **Step 5: Commit**
  Commit changes with appropriate message.
