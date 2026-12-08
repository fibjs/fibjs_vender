# Local patches for libev

Vendored version: 4.33.
Upstream: <http://dist.schmorp.de/libev/>

## 1. Disable child watchers (`EV_CHILD_ENABLE=0`)

File: `CMakeLists.txt`

```cmake
add_definitions(-DEV_CHILD_ENABLE=0)
```

fibjs installs its own `SIGCHLD` handler and calls `waitpid()` for
`child_process`. libev's child watcher also reaps children on `SIGCHLD`; with
both enabled, one library can consume the exit status and the other blocks
forever or fails with `ECHILD`. Disabling the watcher leaves all process
management to fibjs.

History: commits `4b7ea65a9`, `d795a0b58`, `901f704fc`.

## 2. Do not call `epoll_create1()`

File: `src/ev_epoll.inl`, function `epoll_epoll_create()`

Upstream prefers `epoll_create1(EPOLL_CLOEXEC)` when the libc advertises it.
fibjs supports old Linux/Android environments whose libc may not provide the
symbol (or whose kernel rejects the flag), so the wrapper always uses
`epoll_create(256)` followed by `fcntl(fd, F_SETFD, FD_CLOEXEC)`:

```c
epoll_epoll_create (void)
{
  int fd = epoll_create (256);

  if (fd >= 0)
    fcntl (fd, F_SETFD, FD_CLOEXEC);

  return fd;
}
```

History: commit `edee7ab9b` ("avoid epoll_create1 to lower version
requirements").

## 3. Keep kqueue in the recommended backends

File: `src/ev.c`, `ev_recommended_backends()`

Upstream removes `EVBACKEND_KQUEUE` from the recommended set everywhere, and
additionally removes `EVBACKEND_KQUEUE`/`EVBACKEND_POLL` on Apple, so
`ev_default_loop(0)` (fibjs uses `EV_DEFAULT`) falls back to select. The
vendored tree has kept kqueue in the recommended set since the initial import;
`net.backend()` reports the loop backend and the net/fs.watch suites expect
`KQueue` on macOS. Keep these three mask lines commented out:

```c
#ifndef __NetBSD__
// flags &= ~EVBACKEND_KQUEUE;
#endif
#ifdef __APPLE__
// flags &= ~EVBACKEND_KQUEUE;
// flags &= ~EVBACKEND_POLL;
#endif
```

History: predates this file (initial import `65c06bf05`); silently lost in the
v4.33 refresh (`7b54e6614`) and restored on 2026-12-08.

## Notes

- The 2015 macOS 10.11 `ecb_noreturn` workaround (commit `da938d614`) is no
  longer carried. Current upstream already falls back to
  `__attribute__((noreturn))` when C11 `_Noreturn` is unavailable, and modern
  Apple clang accepts the C11 path. Do not re-add it blindly.
- `EV_CHILD_ENABLE=0` is a compile definition, not a source edit, so it is easy
  to lose when the CMake file is regenerated.

## Refresh checklist

1. Replace the sources with the new libev release.
2. Keep `-DEV_CHILD_ENABLE=0` in `CMakeLists.txt`.
3. Re-apply `epoll_epoll_create()` if upstream reintroduces `epoll_create1`.
4. Keep the three kqueue mask lines in `ev_recommended_backends()` commented
   out (see patch 3).
5. Verify:
   - `grep -R epoll_create1 src` prints nothing.
   - `bin/<dist>/fibjs -e 'console.log(require("net").backend())'` prints
     `KQueue` on macOS.
   - Build fibjs and run `fibjs test/process` and `fibjs test/child_process`.
