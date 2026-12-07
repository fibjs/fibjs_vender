# Local patch for nghttp2

Vendored version: 1.71.0.
Upstream: <https://github.com/nghttp2/nghttp2>

## Make `NGHTTP2_EXTERN` empty on Windows

File: `include/nghttp2/nghttp2.h`

Upstream defines `__declspec(dllexport)` while building and
`__declspec(dllimport)` for consumers when `WIN32` (or declspec is available)
and `NGHTTP2_STATICLIB` is not defined. fibjs builds a static library and does
not define `NGHTTP2_STATICLIB` for all consumers, so the header would ask MSVC
for import symbols that the static archive does not provide.

Local change: both branches become empty:

```c
#  ifdef BUILDING_NGHTTP2
#    define NGHTTP2_EXTERN
#  else /* !BUILDING_NGHTTP2 */
#    define NGHTTP2_EXTERN
#  endif /* !BUILDING_NGHTTP2 */
```

History: commit `820e8d287` ("remove Windows-specific export/import
declarations for nghttp2").

The non-Windows visibility branch is untouched. If a shared nghttp2 build is
ever needed, this patch must be revisited; for the current static-only build
the empty macro is correct.

## Refresh checklist

1. Copy the new sources and headers.
2. Re-apply the Windows branch change.
3. Keep the static build and its `-DBUILDING_NGHTTP2 -DHAVE_CONFIG_H`
   definitions; the public headers still need a config include path.
4. Verify on Windows that fibjs links without `__imp_nghttp2_*`, and run
   `fibjs test/http2` on all platforms.
