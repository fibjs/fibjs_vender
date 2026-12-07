# Local patches for blst

Vendored version: 0.3.17.
Upstream: <https://github.com/supranational/blst>

fibjs adds BBS-signature support and builds blst on targets that upstream does
not cover out of the box. The following local changes are required.

## 1. Portable limb selection (`src/vect.h`)

The local header checks `__BLST_NO_ASM__` / `__wasm64__` before the
x86_64/aarch64 branches:

```c
#if defined(__BLST_NO_ASM__) || defined(__wasm64__)
typedef unsigned int limb_t;
# define LIMB_T_BITS    32
...
#elif defined(__x86_64__) || defined(__aarch64__)
...
#else
#  ifdef _LP64
typedef unsigned long long limb_t;
#   define LIMB_T_BITS   64
#  else
typedef unsigned long limb_t;
#   define LIMB_T_BITS   32
#   define __BLST_NO_ASM__
#  endif
#endif
```

Reasons:

- Targets such as mips64, LoongArch64, and RISC-V build with
  `-D__BLST_NO_ASM__`; they must select 32-bit limbs even when the compiler
  defines `_LP64`.
- The generic 64-bit branch uses `unsigned long long` instead of
  `unsigned long`. That keeps the limb and `llimb_t` arithmetic the same width
  on every LP64 target and avoids type mismatches in the no-asm code.

## 2. No-asm C fallback (`src/no_asm.h`)

Local changes:

- Add an include guard (`__BLS12_NO_ASM_H__`).
- Use `unsigned __int64` for `llimb_t` on Windows.
- Replace the C99 variable-length arrays:

  ```c
  limb_t tmp[n+1];
  limb_t tmp[n];
  ```

  with `alloca()` allocations:

  ```c
  limb_t *tmp = alloca(sizeof(limb_t)*(n+1));
  limb_t *tmp = alloca(sizeof(limb_t)*n);
  ```

  MSVC does not implement VLAs, and some older C compilers reject them in
  inline functions. `alloca` is provided by the platform headers already used
  by blst.
- Drop the upstream `__STDC_VERSION__` check that rejected non-C99 compilers.

This file is only compiled for the no-asm targets; the assembly targets use
their own implementations.

## 3. BBS signature support (`src/bbs_server.c`, `include/bbs.h`)

`src/bbs_server.c` includes upstream `server.c` (so it builds in the same
translation unit as the server API) and adds:

- `BLS12_381_G1_P1` and `BLS12_381_G1_P1_XOF` constants.
- `blst_expand_message_xof()`, implemented with the vendored `fips202`
  SHAKE-256 incremental API instead of OpenSSL EVP.
- `blst_hash_to_g1_xof()`.

`include/bbs.h` declares the BBS-specific entry points. fibjs uses these for
BBS blind signatures; upstream blst does not expose them.

The `fips202` dependency is a sibling vender directory
(`fips202/include/fips202.h`). Keep it in the blst build and in `libs.cmake`;
replacing it with OpenSSL EVP would reintroduce an unnecessary OpenSSL
dependency and was intentionally removed in commit `edede25ea`.

## 4. Platform build matrix (`CMakeLists.txt`)

- x64 / ia32 / arm / arm64 on non-Windows: assembler enabled, sources are
  `src/bbs_server.c` + the generated `src/asm/assembly.S`.
- Windows x64 with MSVC: MASM enabled, sources are `src/bbs_server.c` +
  `src/asm/win64/*-x86_64.asm`.
- Other Windows builds (including x64 with clang), mips64, LoongArch64,
  RISC-V, PowerPC, and other targets: `-D__BLST_NO_ASM__`, sources are
  `src/bbs_server.c` only.

`src/asm/` is the pre-generated assembly output from upstream's build, not the
Perl generators. Do not delete it or require Perl at build time.

## Refresh checklist

1. Replace `src/` and `include/` with the new release, keeping
   `src/bbs_server.c` and `include/bbs.h`.
2. Regenerate the assembly for every asm-enabled target from the new release
   and replace `src/asm/`.
3. Re-apply patches 1 and 2.
4. Keep `src/bbs_server.c` / `include/bbs.h` and the `fips202` dependency.
5. Keep the platform matrix in `CMakeLists.txt`; add new no-asm targets to the
   `else()` branch.
6. Build and run `fibjs test/crypto` (BLS/BBS tests).
