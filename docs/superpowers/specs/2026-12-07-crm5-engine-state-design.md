# Design Doc: CR-M5 Engine State Struct Refactoring

## Intent and Why
Currently, the SegVaultDB engine relies on numerous global variables (~100 globals across storage, catalog, query execution, and transaction modules) to track engine state (active database, buffer pools, open tables, transaction locks, MVCC context). This global state prevents running multiple engine instances concurrently and blocks multi-writer support (P1.23). CR-M5 encapsulates this state into an explicit `EngineState` structure, making the engine reentrant, modular, and ready for concurrent multi-writer execution.

## Goals
1. Define a clear `EngineState` struct containing core subsystems state (buffer pool reference, catalog/schema state, transaction table, active locks).
2. Pass `EngineState*` (or context) through execution and storage APIs where appropriate, or maintain a per-thread/per-session reference.
3. Keep backward compatibility with existing single-instance APIs (e.g. wrapper functions that use a default global/static `EngineState` instance).
4. Maintain 100% test pass rate (`make test`).

## Non-Goals
- Full multi-writer execution implementation (this is CR-M5, which is the *prerequisite* for P1.23).
- Rewriting the entire GUI or server networking layers to support multiple engine instances simultaneously (single global instance default remains for the server/GUI).

## Anti-Goals
- Breaking existing SQL syntax, database behavior, or file format compatibility.

## Approaches Considered
1. **Full Dependency Injection**: Pass `EngineState*` down every single function call in the parser, executor, storage, and transaction layers.
   - *Trade-off*: Extremely thorough, but touches thousands of lines of code across all modules, high risk of regression.
2. **Per-Thread / Session Context with Default Global Fallback (Recommended)**: Group global variables into `EngineState`, provide a default global instance for existing code/tests, and allow explicit context passing or thread-local storage where needed.
   - *Trade-off*: Minimal disruption to existing code, safe incremental refactoring, fully backwards compatible while achieving the structural decoupling required for P1.23.

## Detailed Design
- Define `typedef struct EngineState EngineState;` in a central header (e.g., `include/engine_state.h` or `src/storage/buffer_pool.h`).
- Group globals:
  - Buffer pool state & metadata
  - Catalog / database list / table cache pointers
  - Transaction manager / lock table state
- Provide `engine_state_default()` for legacy single-instance calls.
- Refactor module initialization functions (`db_init`, etc.) to accept or initialize an `EngineState`.

## Verification Plan
- Run `make test` to ensure all unit and integration tests (`test_engine`, `test_btree`, `test_sql`, `test_sessions`, etc.) pass without regressions.
