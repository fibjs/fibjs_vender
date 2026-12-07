# Local patches for editline

Vendored version: 2.1.0.
Upstream: <https://github.com/troglobit/editline>

The source files are identical to upstream 2.1.0. There are no source patches
to re-apply.

## Local build configuration

File: `include/config.h`

This is a small hand-written configuration header (the upstream build normally
generates it with `configure`). It enables the Unix backend, ANSI arrows,
`SIGINT`/`SIGSTOP` handling, unique history, `tcgetattr`, `strdup`, and the
terminal bell. Keep it when replacing the sources; without it the library
compiles with the wrong feature set.

## Retired patch: UTF-8 cursor movement

Commit `ea529806e` added a large UTF-8 patch to editline 1.17.1 (whole-glyph
cursor movement, deletion, and display-width handling). Editline 2.1.0 contains
its own UTF-8 implementation, and the vendored `src/editline.c` is byte-for-byte
upstream, so the old patch was intentionally dropped.

When upgrading:

1. Diff the new `src/` against upstream. If the new release does not provide
   equivalent UTF-8 behavior, port the needed parts of `ea529806e` instead of
   assuming they are present.
2. Keep `include/config.h` (or regenerate it with `configure` and verify the
   same options).
3. Run `fibjs test/readline`, including multibyte input and cursor movement.
