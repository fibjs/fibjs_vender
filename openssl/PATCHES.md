# Local patches for OpenSSL

Vendored version: 4.1.1.
Upstream: <https://github.com/openssl/openssl>

The local changes live in `patches/local.patch` and are applied in `series`
order. `tools/upgrade.md` documents the import/upgrade procedure; this file
records what each hunk is for.

## 1. Ed25519 to X25519 conversion helpers

File: `src/crypto/ec/curve25519.c`

Adds two non-upstream helpers used by fibjs' `KeyObject` implementation:

- `ossl_x25519_private_from_ed25519()`: hashes the 32-byte Ed25519 seed with
  SHA-512 and clamps the first 32 bytes into an X25519 private key.
- `ossl_x25519_public_from_ed25519()`: converts an Edwards Y coordinate into
  the Montgomery u coordinate (`u = (1 + y) / (1 - y)`).

Declarations are in `fibjs/include/crypto_util.h`; callers are
`fibjs/src/crypto/KeyObject/KeyObject_priv.cpp` and `KeyObject_pub.cpp`, which
implement Node's `keyObject.export({ format: 'jwk' })`-style `toX25519`
conversion.

These symbols are not exported from libcrypto. They are compiled into the
static libcrypto used by fibjs, so keep the patch in the same translation unit
and keep the fibjs declarations in sync if the signatures change.

## 2. Allow underscore in wildcard certificate labels

File: `src/crypto/x509/v3_utl.c`

Upstream only accepts letters, digits, `-`, and (with `allow_multi`) `.` in the
part matched by a wildcard. Real-world DNS names such as
`mcp_xy.example.com` use underscores even though they are not hostname
characters under RFC 952. The local patch also accepts `_`.

This mirrors the permissive behavior of other TLS stacks and is covered by the
TLS certificate tests.

## 3. Avoid zero-size secure allocation

File: `src/providers/implementations/keymgmt/mac_legacy_kmgmt.c`

When `p->key->data_size` is zero, the upstream code calls
`OPENSSL_secure_malloc(0)`. Some secure-memory backends return `NULL` for a
zero-size request, which is then treated as an allocation failure. The local
patch requests at least one byte:

```c
gctx->priv_key = OPENSSL_secure_malloc(p->key->data_size > 0
        ? p->key->data_size
        : 1);
```

The subsequent `memcpy(..., 0)` remains a no-op, so behavior is unchanged for
non-empty keys.

## Refresh checklist

1. Import the new OpenSSL release with `tools/upgrade.md`.
2. Refresh `patches/local.patch` against the new tree; do not drop a hunk just
   because it applies with fuzz.
3. Confirm `patches/series` still lists only `local.patch` (or update the
   order if a new patch is added).
4. Build and run `fibjs test/crypto` and `fibjs test/tls`.
