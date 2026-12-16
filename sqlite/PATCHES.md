# Local build settings for SQLite

Vendored version: SQLite3 Multiple Ciphers 2.8.0 amalgamation, based on
SQLite 3.54.1.
Upstream: <https://sqlite.org/> and
<https://github.com/utelle/SQLite3MultipleCiphers> (release
`sqlite3mc-2.8.0-sqlite-3.54.1-amalgamation.zip`).

`src/sqlite3.c` is `sqlite3mc_amalgamation.c` (with the local patch below) and
`sqlite3.h` is `sqlite3mc_amalgamation.h`: the standard SQLite API plus the
SQLite3MC extensions (`sqlite3_key`, `sqlite3_rekey`, `sqlite3mc_*`).  The
encryption ciphers are built into the amalgamation and do not link against
libsodium or OpenSSL.  `LICENSE` is the SQLite public-domain notice;
`LICENSE.sqlite3mc` and `THIRD_PARTY_NOTICES.md` cover SQLite3MC and its bundled
cipher components.

SQLite3MC requires the encryption key to be set before any SQL statement
accesses the database file (including the connection PRAGMAs). fibjs therefore
defers the per-connection PRAGMAs in `SQLite::open()` until the first statement
or `SQLite.setKey()` has installed the key; see `ensureInitialized()` in
`fibjs/src/db/sql/SQLite.cpp`.

## Local source patch

`walFramePage()` does its arithmetic in `u32` explicitly.  The original
expression mixes `u32` with `HASHTABLE_NPAGE_ONE`, which is defined through
`sizeof()` and is therefore 64-bit `size_t` on LP64 targets.  Clang 18
targeting mips64 miscompiles the promoted expression when `walFramePage()` is
inlined into `walIteratorInit()`: the 64-bit result carries an extra 2^32 bit
that leaks into the loop induction variable, so `sqlite3WalCheckpoint()` writes
the WAL frame sort index to an invalid address and SIGSEGVs.  Casting the
offset and divisor back to `u32` keeps the expression 32-bit and yields the
same result for every valid frame number.  See `sqlite3.c` `walFramePage()`.

Otherwise the SQLite3MC amalgamation is unmodified. The following compile definitions in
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

1. Download the SQLite3MC amalgamation release matching the desired SQLite
   version: replace `src/sqlite3.c` with `sqlite3mc_amalgamation.c` and
   `sqlite3.h` with `sqlite3mc_amalgamation.h`.
2. Reapply the `walFramePage()` patch above if the SQLite submodule still uses
   the uncast expression.
3. Refresh `LICENSE.sqlite3mc` and `THIRD_PARTY_NOTICES.md` from the release.
4. Keep all three definitions in `CMakeLists.txt`.
5. Build and run `fibjs test/db` (including the SQLite encryption tests).
