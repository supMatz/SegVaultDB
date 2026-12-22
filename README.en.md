# SegVault — a relational DBMS and local development stack in plain C

SegVault is a complete **local development environment** with its own relational database, written by hand in
C11 with no dependencies: a web server with PHP, one site per folder on `NAME.localhost`, HTTPS + HTTP/2 with a
local CA, a reverse proxy for Vite / Next.js / Django, a mail catcher, the **MySQL network protocol** with
concurrent transactions and committed-version reads, an HTTP/JSON API, a SQL editor and visual tools — in one
3 MB package for **Windows** and **Linux**. It is meant as an alternative to XAMPP, UniServerZ and Laragon,
and as a lab for database courses (plans, indexes, buffer pool, log, transactions, triggers).

The main documentation is the Italian [README.md](README.md); this page is a summary.

**Performance (1.8.0, measured 2026-12-02, 16 CPUs, NVMe, same durability):** over the MySQL protocol against
MariaDB 10.11 (the XAMPP line) with 100 000 rows: bulk load ×2.45, primary-key lookups ×1.74 (1 connection) /
×1.61 (8), secondary-index `ORDER BY … LIMIT` ×2.12, filtered full scan ×4.51, a 12-query "WordPress" page ×1.35,
memory 47 vs 268 MB; with 5 million rows on 256 MB of cache: lookups ×3.29 (p99 ×15.6), the page ×8.66, memory 362
vs 382 MB; fsync-bound commits level (×0.96-×1.06). In-process against SQLite 3.54: ahead in 15 of 20 scenarios
(commits ×4.3-×5.9, concurrent writers ×3.9-×4.2, scans and joins ×2.6-×2.7), behind on bulk load (×0.61) and
`ROLLBACK` (×0.57). Long writes let reads through and long reads let writes through: with two readers scanning
a million rows, one writer completes 19 197 short transactions in 2 s instead of 9. Full tables in
[docs/release-notes-v1.8.0.md](docs/release-notes-v1.8.0.md) (Italian).

**Not released yet**: `--replica-of HOST[:PORT]` makes a server an asynchronous replica of a SegVault, MySQL or
MariaDB source (row binlog), with its position kept across restarts. See [docs/replication.md](docs/replication.md)
(Italian). Reactive queries: `POST /api/v1/live` with a `/query` body (reads only), or `SegVaultLive.query(sql, {...})`
in `live.js`, sends the result at once and again whenever it changes.

**New in 2.2.0**: an SQL assistant with a side chat (local models, OpenAI-compatible servers or Claude), a Learn page
with courses and graded exercises, teacher mode, a visual query builder, schema diff, a client for other MySQL/MariaDB
servers, the `VECTOR(N)` type, an in-process engine for Python, Node and .NET, cleaner ER and UML designers, and faster
bulk loads, rollbacks and joins. Same catalog as 2.0.0. Notes in
[docs/release-notes-v2.2.0.md](docs/release-notes-v2.2.0.md) (Italian).

**New in 2.1.0**: live sites (pages hear rows other clients change, over SSE, and `live.js` fades out deleted
rows), screen readers on Linux and Windows, joins and `GROUP BY` larger than memory with lower peaks, shorter
read waits during `ALTER`, `UPDATE` and `INSERT … SELECT`, and sharing a site from its card (cloudflared downloaded
by the app). Same catalog as 2.0.0. Notes in [docs/release-notes-v2.1.0.md](docs/release-notes-v2.1.0.md) (Italian).

**New in 2.0.0** (includes 1.11.0, never released on its own): MySQL-style accounts (roles, column and routine
grants, resource limits, account lock, `REQUIRE SSL`), transactions and dynamic SQL inside stored procedures, *Import
from XAMPP* that also copies the old MySQL databases, a mailbox per site, a full-text index, and a 3 MB Windows
package. Catalog v10: 1.10.x data folders are upgraded on open. Notes in
[docs/release-notes-v2.0.0.md](docs/release-notes-v2.0.0.md) (Italian).

**New in 1.10.0:** autocommit UPDATEs on different tables run in parallel (4 writers 3.2× one; 4 on the same table no longer slower than one), reads on the same
table scale 7.6× with 8 queries, on-disk indexes follow the writes, a MySQL 8 binary log that replicas and Debezium
can stream, point-in-time restore, and constant-memory `ORDER BY`, window functions and JOIN results. Notes in
[docs/release-notes-v1.10.0.md](docs/release-notes-v1.10.0.md) (Italian).

## Download and start

Packages for Windows and Linux are attached to every [release](https://github.com/supMatz/SegVaultDB/releases).

```bash
make                        # ./segvault (desktop app) and ./segvault-server
./segvault                  # asks: SQL editor or API server (data in ./data)
./segvault-server --static www --php auto --mysql-port 3306
```

`segvault-server --help` lists every option: `--token`, `--users` (logins and `GRANT`), `--https`, `--site`,
`--cache-size`, `--synchronous FULL|NORMAL|OFF`, `--audit`, `--backup-every`, ...

**Updating:** at startup the app checks the latest release and says so in the status bar when a newer one exists;
*Help > Update SegVault* downloads `segvault` and `segvault-server` (if it sits in the same folder), checks the SHA-256
and replaces them: just restart. `SEGVAULT_NO_UPDATE_CHECK=1` turns the startup check off.

## What it does

| Area | Details |
|---|---|
| Web | static files, PHP over FastCGI (zero configuration), per-folder sites, `.htaccess` (`mod_rewrite`), CGI, reverse proxy with WebSocket, HTTPS + HTTP/2, IPv6 |
| Database | SQL with subqueries, CTEs (recursive), window functions, `MERGE`, `RETURNING`, `LATERAL`, `JSON_TABLE`, views, constraints, triggers, stored procedures and functions, sequences, generated columns |
| Storage | 4 KB pages with slot directory and free-space map, overflow chains for large rows, in-memory hash / ordered indexes, CLOCK buffer pool |
| Transactions | write-ahead log with compensation records, restartable rollback and recovery, savepoints, row locks for primary-key writes (and table locks for the rest) with deadlock detection, committed-version reads, parallel reads over the MySQL protocol, group commit, configurable durability (`synchronous`) |
| Protocols | HTTP/JSON API with bound parameters and sessions, MySQL protocol (text and prepared statements, TLS, Unix socket) usable by PHP, Python, Java and the `mysql` client |
| Security | users and privileges checked on every table access, saved endpoints with their definer's rights, owner-only data files — see [SECURITY.md](SECURITY.md) |

## More

* [docs/API.md](docs/API.md) — the HTTP API (Italian)
* [docs/FORMATS.md](docs/FORMATS.md) — on-disk formats, guarantees and limits
* [CONTRIBUTING.md](CONTRIBUTING.md) — build, tests (`make test`, fault-injection durability suite), style
* [CHANGELOG.md](CHANGELOG.md) — release notes
* [TODO.md](TODO.md) — engineering roadmap

## Licence

SegVaultDB is free software under the **MIT License** ([LICENSE](LICENSE)); `SELECT @@license` answers `MIT`.
Third-party components (the embedded fonts under the SIL Open Font License, OpenSSL loaded at run time when present,
PHP downloaded by `get-php.cmd`) are listed in [NOTICE](NOTICE).

No telemetry: nothing leaves the computer unless you configure it (proxy / FastCGI targets); `make test-offline`
runs the server suites under a network guard that fails on any non-loopback connection.
