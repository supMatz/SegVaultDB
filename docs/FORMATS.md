# On-disk formats, guarantees and limits

All integers are little-endian. A data directory contains:

| File | Content |
|---|---|
| `segvault.db` | pages of 4096 bytes; page 0 is reserved |
| `segvault.wal` | the transaction log (absent after a clean shutdown) |
| `segvault.cat` | the catalog (databases, tables, views, routines, triggers) |
| `users.dat` | users and grants (text) |
| `sequences.txt`, `segvault.free` | sequence values, free pages left by `VACUUM` |
| `mysql.sock` | the MySQL protocol's Unix socket while the server runs with `--mysql-port` |

## Pages (`segvault.db`)

```
0   uint32 page_id      must equal the page number (checked on every read)
4   uint16 free_space
6   uint16 num_slots    at most (4096 - 12) / 4 = 1021
8   uint16 flags        0x04 chained heap page, 0x08 overflow page, 0x10 free (VACUUM); bits 8-15: next page bits 16-23
10  uint16 next_page_id next page of the table (low 16 bits; 0 = end)
12  slot directory      num_slots × { uint16 offset, uint16 length (0 = deleted) }, growing upwards
    ...                 tuples, growing downwards from the end of the page
```

A page whose header or slot directory is inconsistent is refused (`page_validate`): the statement that
needed it fails with "Page N of the data file is damaged", it never returns fewer rows.

**Rows** are serialised as a NULL bitmap (`(columns + 7) / 8` bytes), then the non-NULL values in column
order: `INT` 4 bytes, `BIGINT` / `FLOAT` 8, `BOOL` 1, text types a `uint16` length (or `0xFFFF` + `uint32`) and
the bytes. A row over 2048 bytes is stored in a chain of **overflow pages** (`uint16` length + data per page)
and the slot holds a 24-byte stub: magic `FF 00 "SVOVF1"`, total length, first page, page count, FNV-1a. A row
whose own bytes have the shape of a stub is always stored through a chain, so a stub is never forged.

**Binary values**: inside the engine byte 0x00 is written as `C0 80` and byte 0xC0 as `C0 81` (0xC0 never
occurs in valid UTF-8). The MySQL protocol, the JSON API, exports and `LENGTH` / `HEX` / ... use the real bytes.

## Transaction log (`segvault.wal`)

A sequence of records `type:1 tx:8 page:4 slot:2 data_len:4 old_len:4 data old`. A record cut short at the
end of the file (crash during a write) ends the log.

| Type | Meaning |
|---|---|
| 1 BEGIN, 2 COMMIT, 3 ABORT | transaction boundaries; ABORT is written only after the undo is on disk |
| 4 INSERT, 5 DELETE, 6 UPDATE | row images (`data` new, `old` old) |
| 7 SAVEPOINT, 8 ROLLBACK_TO | `ROLLBACK_TO` carries the savepoint's log offset: later records are already undone |
| 9 UPDATE_MOVE | a row that moved: `data` = new page:4, new slot:2, new row; `old` = old row |
| 10 CLR | compensation: one undo step (`data` = compensated record offset:8, action:1, row); 1 delete slot, 2 put the row back into its own slot |
| 11 LINK | a new heap page linked after `data` = previous page:4 (recovery recreates both) |

Records of transaction 0 are autocommit statements. Recovery: pass 1 reads the headers and keeps, per
transaction still open, the offsets of its records; pass 2 redoes every page record and CLR in log order (each
is idempotent on the page state); pass 3 undoes, newest first, the records of transactions without COMMIT or
ABORT that no CLR compensates, logging CLRs itself; then the data file is `fsync`ed, the log removed and the
directory `fsync`ed. Any read, memory or write error stops the start with the log left untouched.

## Catalog (`segvault.cat`)

`"SVCAT2\0\0"`, `uint32` version (8 since 1.5; versions 2-7 written by older builds are read and upgraded), `int32` databases, `int32` current
database, `uint32` next page, then per database its name and its tables, views, routines and triggers with an
explicit field-by-field encoding (since v6; growable lists, no fixed-size structures). Columns carry
`flags`: `0x01` UNSIGNED, `0x02` ON UPDATE CURRENT_TIMESTAMP, `0x04` generated, `0x08` own `_ci` collation,
`0x10` own `_bin` collation (the last two since 1.5; older builds ignore them). v7 adds the on-disk B+tree roots,
v8 the tail page and free-space hints of each table. Since 1.3 the file ends with `"CRC1"` + CRC-32 of
everything before it; older files without the trailer are accepted. A catalog that is truncated, damaged or of a
newer version stops the start: it is never replaced by an empty one. It is rewritten through `segvault.cat.tmp`
and an atomic replacement; DDL between two rewrites is in the log (`LOG_CATALOG` records).

## `users.dat`

Text: `user NAME SALT HASH ADMIN NATIVE` lines and, since 1.5, `grantx USER DB TABLE PRIVS` lines with the database
and table names encoded (they may contain spaces); then (since 1.3) `end N` with the number of users: a file whose
count does not match stops the start. Older `grant` lines are still read when unambiguous and skipped otherwise,
never reinterpreted. Builds before 1.5 do not read `grantx` lines: going back to one loses the grants.

## Durability

`SET GLOBAL synchronous = FULL | NORMAL | OFF` (see the README): `FULL` makes every committed write durable
before the answer, `NORMAL` (default) every `COMMIT` and autocommit writes within 100 ms, `OFF` leaves it to
checkpoints. A failed write or `fsync` is never reported as success: the engine stops accepting statements
until it is restarted.

## Isolation

Writes take table locks held until `COMMIT` (deadlocks: error 1213, waits over 30 s: error 1205). Reads of a
table being written by another open transaction see its last committed version. The default level is
`REPEATABLE READ` (`@@transaction_isolation` = `REPEATABLE-READ`), as MySQL / MariaDB: the plain `SELECT`s of a
transaction read the snapshot taken by the first of them, plus the transaction's own changes, without keeping read
locks (a writer never waits for the reader); `UPDATE`, `DELETE` and locking reads (`FOR UPDATE`, `FOR SHARE`) work on
the latest committed version under locks. `SET [GLOBAL | SESSION] TRANSACTION ISOLATION LEVEL …` and
`transaction_isolation = '…'` take effect. Under `READ COMMITTED` every plain `SELECT` sees the latest committed
version and releases its read locks at the end of the statement. A statement that is not tracked row by row (a write to a table with triggers,
`VACUUM`, ...) executed meanwhile renews the snapshot; a DDL waits only for the open transactions that used its tables
(per-table metadata locks; database-level DDL, `VACUUM`, `OPTIMIZE` and `BACKUP` still wait for all of them), and
renews the snapshots of the others. Under `SERIALIZABLE` the read
locks of a transaction are kept until `COMMIT` and committed-version reads are not used (a writer waits for the
reader): table-level serializable isolation (less concurrency; two transactions that read and then write the same
table can deadlock). `READ UNCOMMITTED` runs as `READ COMMITTED`.

Long reads (`SELECT` outside a transaction, also with joins, subqueries, views, `UNION`, `WITH`) give the engine to
waiting writers between pages and keep reading the version of their start.

## Limits

| Limit | Value |
|---|---|
| databases / tables per database | no fixed limit (growable lists; tested with 2 000 tables) |
| columns per table | 1024 |
| indexes and constraints per table | 64 |
| columns of a key | 16 |
| tables in one `SELECT` / arguments of a function call | 61 / 65 535 |
| values per row of `INSERT … VALUES` / tables in `DROP TABLE`, `CHECK TABLE` | 1024 / 65 535 |
| connections at once | HTTP 64 (256 with HTTPS), MySQL 151, SMTP 16 (`--max-http-connections`, `--max-connections`) |
| views, routines, triggers per database | no fixed limit |
| name length | 63 bytes (no backtick or control characters in new names) |
| SQL statement text kept in the catalog (view / routine / trigger body) | 64 KB |
| one text value | 16 MB; a serialised row 64 MB |
| page | 4096 bytes; up to 2²⁴ pages (64 GB) per data file |
| HTTP request target / header field | 8 KB / see `server.c` (`Authorization` 4 KB), else 414 / 431 |
| page cache | 1/8 of the RAM, 4-512 MB (`--cache-size`, `SET GLOBAL cache_size`) |
