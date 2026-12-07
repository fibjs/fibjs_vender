# Local patch for Brotli

Vendored version: 1.2.1 (C library only: `c/{common,enc,dec,include}`).
Upstream: <https://github.com/google/brotli>

## Skip the `model` attribute on unsupported targets

File: `c/common/platform.h`, `BROTLI_MODEL` definition

Upstream enables `__attribute__((model(M)))` whenever the compiler advertises
it. Clang for LoongArch64 rejects the attribute, and the IA64 target has the
same problem, so the build fails while compiling the constant tables.

Local change:

```c
#if !defined(BROTLI_MODEL) && BROTLI_GNUC_HAS_ATTRIBUTE(model, 3, 0, 3) && \
    !defined(BROTLI_TARGET_IA64) && !defined(BROTLI_TARGET_LOONGARCH64)
#define BROTLI_MODEL(M) __attribute__((model(M)))
#else
#define BROTLI_MODEL(M) /* M */
#endif
```

This only changes code placement (the "small" model); it is not a functional
change. Keep the `!defined(BROTLI_MODEL)` guard so a caller can override it.

History: commit `9781f49e7` ("skip the model attribute on LoongArch64 and
IA64").

## Refresh checklist

1. Copy the `c/` subtree from the new release.
2. Re-apply the `BROTLI_MODEL` guard in `c/common/platform.h`.
3. Verify the LoongArch64/IA64 cross builds (or at least compile
   `c/common/constants.c` with the target clang), and run `fibjs test/zlib`
   (Brotli is exposed through the zlib module).
