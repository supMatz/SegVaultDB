# Design Doc: CR-M5 Engine State Migration

## Intent and Why
The engine still relies on many global variables for its core subsystems (buffer pool, catalog, transaction manager, session state, etc.). This makes the engine non-reentrant and blocks multi-writer support (P1.23). Following the successful creation of `EngineState` in Task 1, we must now migrate these global variables into the `EngineState` structure incrementally.

## Goals
1. Identify and categorize global variables into core subsystem categories (Storage, Catalog, Transaction, Session).
2. Migrate globals into `EngineState` incrementally without breaking existing functionality.
3. Update initialization code to populate `EngineState` properly.
4. Maintain backward compatibility via `engine_state_default()`.

## Anti-Goals
- Migrating everything in one go (risk of breakage is too high).
- Changing public APIs unless absolutely necessary.

## Approaches Considered
1. **Module-by-Module Migration**: Identify all globals for a specific module (e.g., Buffer Pool, Catalog) and move them to `EngineState` in one task.
   - *Pros*: Logical grouping, easier to test.
   - *Cons*: Might be large tasks.
2. **Variable-by-Variable Migration**: Too slow and error-prone.

*Decision*: Approach 1 (Module-by-Module). We will start with Storage/Buffer Pool globals, then Catalog, then Transaction, etc.

## Verification Plan
- Run `make test` after each module migration.
- Verify benchmarks for regressions.
