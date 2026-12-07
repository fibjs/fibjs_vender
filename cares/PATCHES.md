# Local build integration for c-ares

Vendored version: 1.34.9.
Upstream: <https://github.com/c-ares/c-ares>

The library sources are unmodified. c-ares normally generates its build
configuration with `configure` or CMake, which is not usable for fibjs'
cross-compilation matrix, so this directory carries a fixed, per-platform
configuration. Keep the layout and the definitions below when upgrading.

## Source provenance

Use the GitHub tag archive, not the release tarball:

```text
https://github.com/c-ares/c-ares/archive/refs/tags/v1.34.9.tar.gz
```

The release tarball does not contain `config/<os>/ares_config.h`, and its
`include/ares_build.h` is generated on the build host. Both are unsuitable for
cross builds.

## `include/ares_build.h`

This file is upstream's `ares_build.h.dist` (the "non-configure systems"
version) renamed to `ares_build.h`. It selects sizes and types from compiler
predefines and has `_WIN32` and `__GNUC__` branches, so it does not bake in the
build host's probe results.

Do not replace it with a configure-generated `ares_build.h`. If a new release
renames or changes `ares_build.h.dist`, port the differences explicitly.

## `config/<os>/ares_config.h`

POSIX builds define `HAVE_CONFIG_H`, and `ares_setup.h` includes the selected
file. `CMakeLists.txt` chooses the directory:

- `linux`: generated in this tree from the vendored sources with
  `./configure --disable-shared`. It is used for both glibc and musl/Alpine.
- `darwin`: used for macOS.
- `iphone`: a copy of `darwin` without `HAVE_SYS_RANDOM_H` (the iOS SDK has no
  `<sys/random.h>`; c-ares falls back to `arc4random_buf`).
- `android`: `BUILD_OS` is used instead of `CMAKE_SYSTEM_NAME`, because the
  Android build uses a standalone NDK toolchain and CMake sees the Linux host.
  bionic has no `getservbyport_r()` / `getservbyname_r()`, so both are undefined.
- `freebsd`, `netbsd`, `openbsd`, `sunos`, `aix`, `cygwin`: kept from the
  configurations node uses for c-ares 1.34.x.

If a platform reports a missing macro, regenerate its file with that platform's
`configure` (or CMake) and compare the result; do not hand-edit unrelated
entries.

## Windows

Windows does not use `ares_config.h`. `ares_setup.h` uses
`src/lib/config-win32.h` instead. `CMakeLists.txt` defines:

- `CARES_STATICLIB`
- `CARES_PULL_WS2TCPIP_H=1`
- `_WINSOCK_DEPRECATED_NO_WARNINGS`

## POSIX compile definitions

`CMakeLists.txt` adds:

- `CARES_STATICLIB`
- `HAVE_CONFIG_H`
- `_GNU_SOURCE`
- `_LARGEFILE_SOURCE`
- `_FILE_OFFSET_BITS=64`
- `-std=gnu11` (c-ares 1.34 is C99+; node also builds it as gnu11)

## Refresh checklist

1. Download the new GitHub tag archive and replace `include/` and `src/lib/`.
2. Rename the new `ares_build.h.dist` to `include/ares_build.h`.
3. Keep `config/<os>/ares_config.h`; regenerate `config/linux` with
   `./configure --disable-shared` if the configure probes changed.
4. Keep the per-OS selection and compile definitions in `CMakeLists.txt`.
5. Update the version in `README.md` if it is still stale.
6. Build and run `fibjs test/net` (the DNS tests cover `dns.resolve*`,
   `dns.reverse`, and `Resolver`).
