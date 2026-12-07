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

### Task 2: Migrate Catalog Globals

**Files:**
- Modify: `Makefile`, `src/storage/engine_state.h`, `src/storage/engine_state.c`, `src/bridge/db_int.h`, `src/bridge/db_api.c`
- Test: `make test`

**Interfaces:**
- Consumes: `EngineState*` from `engine_state_default()`.
- Produces: Updated `EngineState` with catalog pointer; refactored `g_db.catalog` usage.

- [x] **Step 1: Fix Makefile `BTREE_TEST_SRCS`**
  Add `src/storage/engine_state.c` to `BTREE_TEST_SRCS`.

- [x] **Step 2: Update `EngineState` struct**
  Add `struct Catalog* catalog;` to `src/storage/engine_state.h`.

- [x] **Step 3: Refactor globals in `src/bridge/` and others**
  Modify functions to use `engine_state_default()->catalog` instead of `g_db.catalog`.

- [x] **Step 4: Verify with `make test`**
  Ensure all tests still pass, including `test_btree`.

- [x] **Step 5: Commit**
  Commit changes with appropriate message (no co-author trailer).

---

### Task 3: Migrate Transaction Manager Globals

**Files:**
- Modify: `src/storage/engine_state.h`, `src/bridge/db_int.h`, `src/bridge/db_api.c`
- Test: `make test`

**Interfaces:**
- Consumes: `EngineState*` from `engine_state_default()`.
- Produces: Updated `EngineState` with `txm` pointer; refactored `g_db.txm` usage.

- [x] **Step 1: Update `EngineState` struct**
  Add `TxManager* txm;` to `src/storage/engine_state.h`.

- [x] **Step 2: Refactor globals in `src/bridge/db_api.c`**
  Modify functions to use `engine_state_default()->txm` instead of `g_db.txm`.

- [x] **Step 3: Remove `TxManager* txm;` from `DbEngine` in `src/bridge/db_int.h`**

- [x] **Step 4: Verify with `make test`**
  Ensure all tests still pass.

- [x] **Step 5: Commit**
  Commit changes with appropriate message (no co-author trailer).
