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

## 3. Keep the fork/exec path on Android

File: `src/unix/process.c`

libuv 1.53 added a `posix_spawn()` fast path. bionic only declares the
`posix_spawn` / `posix_spawnattr_*` / `posix_spawn_file_actions_*` functions
for API level 28 and later, while fibjs builds Android at API 25. The runtime
probe already leaves `posix_spawn_works` at zero on Android, so the fast path
was never used there; only the declarations were missing.

The local patch guards the complete posix_spawn implementation, its state, and
the call site with `#if !defined(__ANDROID__)`, so Android compiles and uses
the existing fork/exec path. This is a compile-time guard, not a runtime
fallback: do not remove it by defining `__ANDROID_API__=28` unless the minimum
supported Android API is raised and the runtime probe is updated as well.

History: added during the 2026-12 libuv 1.53 upgrade after the Android arm CI
build failed with implicit declarations of the posix_spawn family.

## 4. Build definitions and source lists

File: `CMakeLists.txt`

Keep these when refreshing:

- `CMAKE_C_STANDARD 11`: libuv 1.53 requires C11.
- `_WIN32_WINNT=0x0A00`: libuv 1.53 calls
  `GetSystemTimePreciseAsFileTime()`, which the Windows SDK only declares for
  `_WIN32_WINNT >= 0x0602`. Upstream uses the Windows 10 baseline; the old
  `0x0600` definition makes MSVC/clang report an implicit declaration.
- `-D__QEMU__=1` on Linux: the cross-architecture CI builds run under QEMU and
  libuv uses this to avoid unsupported CPU instructions.
- Source lists must match the new release. `src/strtok.c` and the
  Linux/Android/BSD/Apple source groups are easy to miss; a missing file
  usually shows up as an undefined symbol only in debug builds or on one
  platform.
- `set(CMAKE_C_VISIBILITY_PRESET hidden)` is intentional and works together
  with patch 1.

## 5. RISC-V pause encoding

File: `src/uv-common.c`, `uv__cpu_relax()`

Upstream emits the Zihintpause hint as:

```c
__asm__ volatile(".insn 0x0100000f" ::: "memory");
```

clang 18's RISC-V integrated assembler rejects the generic `.insn` form with
`error: expected instruction format`. The local patch emits the same encoding
as data:

```c
__asm__ volatile(".word 0x0100000f" ::: "memory");
```

This keeps the intended `fence w, 0` / `pause` hint on RISC-V 64 without
requiring a newer assembler. Do not replace it with an empty compiler barrier;
the spin loop relies on the hint.

## 6. Fall back to fork/execve when `posix_spawn()` rejects `POSIX_SPAWN_SETSID`

File: `src/unix/process.c`, `uv__spawn_and_init_child()`

libuv decides at compile time that `POSIX_SPAWN_SETSID` is usable whenever the
build headers define it, but the flag was only added in glibc 2.26. A binary
built against a newer glibc can run on an older one: fibjs releases target
glibc 2.15, and the flag is present in the Ubuntu 20.04 build headers (glibc
2.31). At run time glibc 2.15 rejects the unknown flag with `EINVAL`, which
broke every detached spawn - including the `fibjs <package-script>` command
runner, whose shell wrapper is spawned with `detached: true`.

`uv__spawn_and_init_child()` now treats `UV_EINVAL` like `UV_ENOSYS` and falls
back to the fork/execve implementation. Newer glibcs keep the faster
`posix_spawn()` path; old glibcs are correct instead of failing. Do not narrow
this to `POSIX_SPAWN_SETSID` alone without a runtime libc-version probe: the
compile-time constant describes the headers, not the libc that actually loads
the binary.

History: added during the glibc 2.15 baseline work after the Ubuntu 12.04 CI
run failed `test/child_process` with `EINVAL: invalid argument, spawn /bin/sh`.

## 7. Ignore fsevents for the watched directory itself

File: `src/unix/fsevents.c`, `uv__fsevents_event_cb()`

libuv 1.44 dropped root-directory events before turning an fsevents path into
a `uv_fs_event_cb` filename:

```c
/* Ignore events with path equal to directory itself */
if (len <= 1 && (flags & kFSEventStreamEventFlagItemIsDir))
  continue;
```

Upstream 1.53 no longer has that filter, so a recursive `fs.watch()` reports
the watch root right after `uv_fs_event_start()` as a `rename` event whose
filename is the root's basename. fibjs's `test/fs/fswatch_test.js` (and the
Node-era behavior) expects no event for the root itself; keep the filter.

History: the filter was upstream in 1.44.2; removed by the v1.53.0 sources.

## 8. Dispatch non-overlapped pipe writes after the write callback

File: `src/win/pipe.c`, `uv__process_pipe_write_req()`

On Windows, a stdio pipe (a child process's stdin/stdout/stderr, or any pipe
opened on a handle without `FILE_FLAG_OVERLAPPED`) is served by
`UV_HANDLE_NON_OVERLAPPED_PIPE`: `uv__pipe_write_data()` appends the request to
`non_overlapped_writes_tail` and only starts a thread pool worker when
`write_reqs_pending == 0`.

Upstream 1.53 dispatches the next queued write *before* `req->cb`, but
decrements `write_reqs_pending` *after* the callback.  While the callback runs
the counter is non-zero, so a write issued re-entrantly from inside the write
callback is queued and never dispatched, and no completion is pending that
could dispatch it later: the pipe stops working permanently.  fibjs queues its
next `uv_write` from the previous write callback (see `AsyncWrite::on_write()`
in `fibjs/include/UVStream.h`), so on Windows every child stdio pipe stalls
right after the first write whose successor is issued in the same tick.

libuv 1.44.2 had the dispatch after the decrement, keyed on the queue being
non-empty:

```c
  handle->stream.conn.write_reqs_pending--;
  if (handle->flags & UV_HANDLE_NON_OVERLAPPED_PIPE &&
      handle->pipe.conn.non_overlapped_writes_tail) {
    uv__queue_non_overlapped_write(handle);
  }
```

Local shape: clear `non_overlapped_write_active` before the callback, then
dispatch after `write_reqs_pending--`, guarded by the queue being non-empty,
no active write, and the handle not closing.

History: regression introduced by the v1.53.0 sources.  Symptom: on Windows,
`fibjs test/child_process` hangs after `SubProcess::stderr/stdout exist`, and
a child that writes through a pipe stops at the first `console.print()`;
`fibjs temp/win-pipe-probe2.js mixed` reproduces it in isolation.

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
2. Re-apply patch 1 (`UV_EXTERN`), patch 2 (`accept4` aliases), patch 3
   (Android posix_spawn guard), patch 5 (RISC-V pause encoding), patch 6
   (`posix_spawn` EINVAL fallback), patch 7 (fsevents root filter), and patch 8
   (dispatch non-overlapped pipe writes after the callback).
3. Update `CMakeLists.txt` source lists against upstream. Keep C11, hidden
   visibility, `_WIN32_WINNT=0x0A00`, `__QEMU__`, and the platform groups.
4. Verify:
   - `grep -n "define uv__accept4" src/unix/core.c` prints only commented lines.
   - `grep -n 'visibility("default")' include/uv.h`
   - `grep -n "!defined(__ANDROID__)" src/unix/process.c` finds the guard.
   - `grep -n "UV_EINVAL" src/unix/process.c` finds the old-glibc fallback.
   - `grep -n "0x0100000f" src/uv-common.c` finds the RISC-V encoding.
   - `grep -n "Dispatch the next queued non-overlapped" src/win/pipe.c` finds
     patch 8 (the dispatch must sit after `req->cb`).
   - Build release and debug; build Android at API 25 and run
     `fibjs test/net`, `fibjs test/fs`, and `fibjs test/process`.
