# Local build settings for SQLite

Vendored version: 3.54.1 amalgamation.
Upstream: <https://sqlite.org/>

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

Otherwise the SQLite sources are unmodified. The following compile definitions in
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
