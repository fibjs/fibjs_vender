# Local patches for libuv

Vendored version: 1.53.0.
Upstream: <https://github.com/libuv/libuv>

## 1. Export the public API from the static library

File: `include/uv.h`, `UV_EXTERN` block

fibjs links libuv statically but loads addons that call libuv symbols. The
default static build defines `UV_EXTERN` as empty, and the build also sets
`CMAKE_C_VISIBILITY_PRESET hidden` (see `CMakeLists.txt`), so those symbols
would be local/hidden and the addon link would fail.

Local definition:

- Windows static build: `__declspec(dllexport)`
- GCC/Clang: `__attribute__((visibility("default"))) __attribute__((used))`
- other compilers: empty

History: commit `0d164b136` ("export uv functions in the symbol table to
support being referenced in addons"). Hidden visibility comes from commit
`9804f4f71`.

Do not replace this with the upstream `UV_EXTERN` block. On Windows the
`dllexport` annotation is what lets an addon resolve the symbols through the
final `fibjs` module.

## 2. Disable `accept4()` / `paccept()`

File: `src/unix/core.c`

The three alias definitions are commented out:

```c
// #  define uv__accept4 accept4                    /* FreeBSD */
// #  define uv__accept4(...) paccept(...)          /* NetBSD */
// # define uv__accept4 accept4                     /* Linux */
```

Without `uv__accept4`, `uv__accept()` falls back to `accept()` followed by
`uv__cloexec()` and `uv__nonblock()`. This avoids `accept4` / `paccept`
runtime dependencies on old Linux/Android kernels and libcs, at the cost of two
extra syscalls per accepted connection.

History: commit `490a366b0` ("disable using accept4").

## 3. Build definitions and source lists

File: `CMakeLists.txt`

Keep these when refreshing:

- `CMAKE_C_STANDARD 11`: libuv 1.53 requires C11.
- `-D__QEMU__=1` on Linux: the cross-architecture CI builds run under QEMU and
  libuv uses this to avoid unsupported CPU instructions.
- Source lists must match the new release. `src/strtok.c` and the
  Linux/Android/BSD/Apple source groups are easy to miss; a missing file
  usually shows up as an undefined symbol only in debug builds or on one
  platform.
- `set(CMAKE_C_VISIBILITY_PRESET hidden)` is intentional and works together
  with patch 1.

## Obsolete patches

- `TARGET_OS_IPHONE` in `src/unix/fsevents.c`: the local 2025 change removed
  the iOS guard, and upstream 1.53 already has the same conditional. No edit is
  needed now. Re-check when upgrading: if upstream reintroduces
  `#if TARGET_OS_IPHONE || MAC_OS_X_VERSION_MAX_ALLOWED < 1070`, decide again
  whether the iOS build needs the guard.
- `src/strtok.c` was added locally to fix a debug link error in an older libuv.
  It is part of the upstream 1.53 source list and must stay.

## Refresh checklist

1. Replace `include/`, `src/`, and `LICENSE` with the new release.
2. Re-apply patch 1 (`UV_EXTERN`) and patch 2 (`accept4` aliases).
3. Update `CMakeLists.txt` source lists against upstream. Keep C11, hidden
   visibility, `__QEMU__`, and the platform groups.
4. Verify:
   - `grep -n "define uv__accept4" src/unix/core.c` prints only commented lines.
   - `grep -n 'visibility("default")' include/uv.h`
   - Build release and debug; run `fibjs test/net`, `fibjs test/fs`, and
     `fibjs test/process`.
