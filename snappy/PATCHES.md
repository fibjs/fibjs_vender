# Local patches for Snappy

Vendored version: 1.3.1.
Upstream: <https://github.com/google/snappy>

The source files are identical to upstream 1.3.1. There are no source patches
to re-apply.

## Checked-in generated stubs

File: `include/snappy-stubs-public.h` (and the copy under `src/`)

Upstream generates this header at configure time from
`snappy-stubs-public.h.in`. The vendored build does not run the upstream CMake
generation, so the generated header is checked in. It defines the version
macros and, on Windows, a `snappy::iovec` type because Windows has no
`<sys/uio.h>`.

When upgrading:

1. Regenerate the header with the new release's build and replace the checked-in
   copy.
2. Keep both copies (`include/` and `src/`) in sync.
3. Verify the version macros match the new release.

## Retired patch: Windows `ssize_t`

Commit `807d94bb7` changed a local Windows `ssize_t` typedef to `intptr_t` in
the old stubs header. Snappy 1.3.1 no longer uses `ssize_t` in its public API
and does not define it in the stubs header, so the patch is obsolete. Do not
re-add a global `ssize_t` typedef; it conflicts with modern MSVC/UCRT headers.

## Refresh checklist

1. Replace `include/` and `src/` with the new release.
2. Regenerate `snappy-stubs-public.h` and check it in.
3. Build and run `fibjs test/encoding` (and any compression tests that use
   Snappy).
