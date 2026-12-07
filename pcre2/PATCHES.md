# Local patch for PCRE2

Vendored version: 10.49.
Upstream: <https://github.com/PCRE2Project/pcre2>

## Windows: do not use `dllimport` in the public header

File: `pcre2.h`, `PCRE2_EXP_DECL` block

Upstream:

```c
#if defined(_WIN32) && !defined(PCRE2_STATIC)
#  define PCRE2_EXP_DECL  extern __declspec(dllimport)
#elif defined __cplusplus
#  define PCRE2_EXP_DECL  extern "C"
#else
#  define PCRE2_EXP_DECL  extern
#endif
```

Local:

```c
#if defined(_WIN32) && !defined(PCRE2_STATIC)
#  define PCRE2_EXP_DECL  extern "C"
#elif defined __cplusplus
#  define PCRE2_EXP_DECL  extern "C"
#else
#  define PCRE2_EXP_DECL  extern
#endif
```

fibjs builds PCRE2 as a static library (`CMakeLists.txt` defines
`PCRE2_STATIC` for the library itself), but not every consumer translation unit
defines `PCRE2_STATIC`. With the upstream header, those consumers compile calls
as `__declspec(dllimport)`, and MSVC then expects an import library /
`__imp_pcre2_*` symbols that do not exist in a static build (`LNK2019` /
`LNK4217`). The local definition keeps C++ linkage (`extern "C"`) without the
import annotation.

This branch is only valid for C++ translation units. A C consumer on Windows
must define `PCRE2_STATIC` (as the library build does). If a C consumer is
added, extend the patch with an `#ifdef __cplusplus` split instead of using
`extern "C"` for C.

History: the change came in with the original PCRE2 import (commit
`602d83ed3`), was lost during the 10.49 upgrade, and was restored in the
2026-12 dependency audit.

## Refresh checklist

1. Copy the new PCRE2 sources and headers.
2. Re-apply the `PCRE2_EXP_DECL` change.
3. Keep `-DPCRE2_STATIC` in `CMakeLists.txt`.
4. Verify on Windows that fibjs and addons link without `__imp_pcre2_*`
   references, and run the full test suite on Linux/macOS.
