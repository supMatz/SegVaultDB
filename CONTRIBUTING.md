# Contributing

## Build

```bash
make -j"$(nproc)"          # GUI (segvault) + server (segvault-server), Linux / X11
make server                # only segvault-server
make windows               # MinGW-w64 cross build: segvault.exe, segvault-server.exe
```

C11, no external dependencies except X11 / Xft for the GUI and, optionally, OpenSSL (loaded at run time)
for HTTPS. The build must stay free of warnings (`-Wall -Wextra`, `-D_FORTIFY_SOURCE=2`).

## Tests

```bash
make test                  # every suite (about 2 minutes on 16 cores with -j16)
make test-asan             # the suites under AddressSanitizer + UndefinedBehaviorSanitizer
make test-tsan             # parallel reads, long reads and writes yielding to each other, PHP, sessions, HTTP server and web under ThreadSanitizer
make test-win              # Windows-only code: MinGW build run under wine
make bench                 # bench/suite.c against SQLite (median of 3 runs), fails on a >15 % regression vs bench/baseline.json
make bench-wire            # the same client over the MySQL protocol against MariaDB (MARIADB_DIR=<extracted binary tarball>)
```

* `tests/test_durability.c` is built with `-DSV_FAULT_INJECTION`: every `write` / `pwrite` / `fsync` /
  `pread` of the engine goes through shims that can fail or stop the process at the N-th call. Use it for
  anything that touches the WAL, the buffer pool, the catalog or recovery: a change there is not done until
  it survives a crash at every write.
* **Allocations** in the engine (`src/catalog`, `storage`, `table`, `index`, `query`, `tx`, `bridge`) go
  through `include/sv_alloc.h`: `sv_malloc` / `sv_calloc` / `sv_realloc` / `sv_strdup` stop the process with
  an "out of memory" message when the system refuses memory (committed data is recovered from the log at the
  next start); only allocations whose size comes from the data and can be unreasonable use `sv_try_*`, and
  their callers must turn `NULL` into a statement error. Never call `malloc` directly there. The durability
  suite fails the N-th allocation of a workload for ~400 values of N (`SV_OOM_ALL=1 ./test_durability` for
  every N) and checks the outcome after a restart.
* A bug fix comes with a test that fails without the fix.
* Engine changes that affect files on disk must keep reading the files of the previous release (see
  `docs/FORMATS.md`).

## Style

* Comments and messages in the code are in Italian, user-facing error messages in English (as MySQL).
* Prefer small, self-contained changes; keep functions near the code they serve.
* `TODO.md` is the engineering roadmap: when you fix an item, mark it and add a short **Fixed** note
  saying what changed and which test covers it.

## Licence of contributions

SegVaultDB is MIT-licensed ([LICENSE](LICENSE)). By sending a pull request you agree that your contribution is
released under the same licence (inbound = outbound); no separate CLA is needed. New third-party code or assets go
into [NOTICE](NOTICE) with their licence.

## Commits

Short English summary line (`WAL: compensation records for ROLLBACK`), details in the body if needed.
