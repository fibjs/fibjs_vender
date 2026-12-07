# Local build settings for SQLite

Vendored version: 3.54.1 amalgamation.
Upstream: <https://sqlite.org/>

The SQLite sources are unmodified. The following compile definitions in
`CMakeLists.txt` are part of the integration contract and must be kept.

## `SQLITE_THREADSAFE=2`

Multi-thread mode: each database connection must be used by one thread at a
time, but different connections can be used concurrently. This is the mode
fibjs has shipped with. Do not switch to serialized mode (`=1`) or single-thread
mode (`=0`) without auditing all `DbConnection` / `Db` users, including worker
threads.

## `HAVE_GETHOSTUUID=0`

Prevents SQLite from calling `gethostuuid()` on platforms where the function is
unavailable or requires extra linking. fibjs does not use SQLite's host identity
features.

## `SQLITE_ENABLE_FTS5`

Required by the fibjs `db` module to expose FTS5 virtual tables. Dropping it
removes `USING fts5` support at runtime and breaks the FTS tests.

## Refresh checklist

1. Replace `sqlite3.c` / `sqlite3.h` with the new amalgamation.
2. Keep all three definitions in `CMakeLists.txt`.
3. Build and run `fibjs test/db`.
