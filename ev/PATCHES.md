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
4. Verify:
   - `grep -R epoll_create1 src` prints nothing.
   - Build fibjs and run `fibjs test/process` and `fibjs test/child_process`.
