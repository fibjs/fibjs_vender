# Local patches for minizip

Vendored source: zlib 1.4 `contrib/minizip` (this directory is named `unzip`).
Upstream: <https://github.com/madler/zlib/tree/v1.4/contrib/minizip>

Two local changes are required. Both force minizip to use the 32-bit stdio API;
they are not cosmetic and must be re-applied after every upgrade.

## 1. Build with `USE_FILE32API`

File: `CMakeLists.txt`

```cmake
add_definitions(-DUSE_FILE32API)
```

`USE_FILE32API` makes `ioapi.h` map `fopen64` / `ftello64` / `fseeko64` to the
32-bit `fopen` / `ftell` / `fseek`. fibjs has shipped this since 2016 to avoid
64-bit stdio ABI problems on older ARM/Android toolchains.

Trade-off: the minizip layer cannot address files larger than 2 GiB (4 GiB with
unsigned offsets). fibjs accepts this limitation for portability.

History: commit `2762f212f` ("disable minizip 64-bit file I/O", 2016).

## 2. Remove the `__USE_FILE_OFFSET64` block from `ioapi.h`

Files: `include/ioapi.h`, `src/ioapi.h`

Delete the upstream block:

```c
#if (!defined(_WIN32)) && (!defined(WIN32)) && (!defined(__APPLE__)) && (!defined(__ANDROID_API__) || __ANDROID_API__ >= 24)
  ...
  #define __USE_FILE_OFFSET64
  #define __USE_LARGEFILE64
  #define _LARGEFILE64_SOURCE
  #define _FILE_OFFSET_BIT 64
#endif
```

The block defines `__USE_FILE_OFFSET64` and friends in a public header, after
`<stdio.h>` may already have been included. Defining `__USE_FILE_OFFSET64` at
that point changes the declarations of `fopen`, `fstat`, etc. to their 64-bit
variants for code compiled later in the same translation unit, while code
compiled earlier used the 32-bit ABI. On some 32-bit ARM Linux systems this
mismatch caused runtime failures (`FILE *` / `stat` layout mismatch).

History: commit `1f6b7f16c` ("disable OFFSET64 to fix runtime error on arm
linux", 2019).

## Refresh checklist

1. Copy `contrib/minizip/{ioapi.h,ioapi.c,unzip.*,zip.*,crypt.h,mztools.*}` from
   the new zlib release into `include/` and `src/` as before.
2. Re-apply patch 1 in `CMakeLists.txt`.
3. Re-apply patch 2 to **both** `include/ioapi.h` and `src/ioapi.h`.
4. Verify:
   - `grep -R USE_FILE32API CMakeLists.txt`
   - `grep -R "__USE_FILE_OFFSET64" .` prints nothing.
   - Build fibjs and run `fibjs test/zip`.
