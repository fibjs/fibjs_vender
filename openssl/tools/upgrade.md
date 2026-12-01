# OpenSSL upgrade guide

Current snapshot: **4.1.0** (`tools/targets.json`).

`vender/openssl/tools` holds the generator only. `include/`, `src/`, `cmake/`
and `patches/` form the snapshot that fibjs compiles directly with CMake.

## 1. Layout

| Path | Content |
| --- | --- |
| `include/` | Public, internal and generated headers, shared by all targets |
| `src/crypto`, `src/providers`, `src/ssl` | Sources compiled into `libopenssl.a` |
| `src/**/gen/<target>/` | Perlasm output per target |
| `cmake/<target>.cmake` | Source list and definitions per target |
| `patches/` | Local patches, applied in `series` order |
| `tools/` | `gen.js`, `targets.json`, `gen_config.json`, config templates |

`CMakeLists.txt` selects `cmake/<target>.cmake` from `BUILD_OS`/`BUILD_ARCH`.

## 2. Prerequisites

| Requirement | Use |
| --- | --- |
| Perl | Configure, `dofile`, perlasm |
| C compiler | perlasm compiler probes (a cross compiler is preferred) |
| NASM | `VC-*` targets; a stub is generated when none is installed |
| fibjs or Node.js | run `tools/gen.js` |
| git | apply `patches/series` |

## 3. Download the source

```sh
cd vender/openssl
mkdir -p build
curl -L -o build/openssl-4.1.0.tar.gz \
  https://github.com/openssl/openssl/releases/download/openssl-4.1.0/openssl-4.1.0.tar.gz
echo "50c17baf54cb008f6ce42d50deb4b28050a1aad711636cabd4b241c7e90cc2fd  build/openssl-4.1.0.tar.gz" | sha256sum -c
tar xzf build/openssl-4.1.0.tar.gz -C build/
```

`build/` is ignored by git.

## 4. Set the version

Edit `tools/targets.json`:

```json
{
  "version": "4.1.0",
  "targets": [ ... ]
}
```

Adjust `configure` and `cc_prefix` for every target whose name or architecture
changed.

## 5. Update the patches

1. Put local patches in `patches/`.
2. List them in `patches/series`, one file per line.
3. Start patch paths with `openssl/`, e.g.
   `a/openssl/src/crypto/ec/curve25519.c`.
4. Keep them applying with `git apply -p1 --whitespace=nowarn` from `vender/`.

The current series contains `local.patch` only.

## 6. Generate the snapshot

```sh
cd vender/openssl
../../bin/Linux_x64_release/fibjs tools/gen.js
```

Options:

| Option | Effect |
| --- | --- |
| `--src <dir>` | Source tree, default `build/openssl-<version>` |
| `--version <ver>` | Override the version in `targets.json` |
| `--targets a,b` | Process the listed targets only; `linux_x64` still runs because the shared headers come from it. The snapshot keeps only the selected targets, so follow it with a full run before committing |
| `--jobs <n>` | `make -j` parallelism, default CPU count |
| `--skip-generation` | Reuse `build/<target>`, then re-copy, re-patch and rewrite `cmake/` |
| `--no-patch` | Skip `patches/series` |

For each target `gen.js` runs:

```text
Configure → make build_generated → make <generated .c/.h/.inc> → make <generated .s/.S>
```

Windows targets replay the generated nmake recipes on the build host.

## 7. Check the snapshot

```sh
grep OPENSSL_VERSION_STR include/openssl/opensslv.h
find src -path '*/gen/*' -type f | wc -l
git status --short
```

## 8. Build

Host build:

```sh
cmake -S vender/openssl -B /tmp/build-ossl \
  -DBUILD_OS=Linux -DBUILD_ARCH=x64 -DBUILD_TYPE=release \
  -DBT_BIN_DIR=/tmp/ossl-bin -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/build-ossl --target openssl -j8
```

Cross build (arm64 as an example):

```sh
cmake -S vender/openssl -B /tmp/build-ossl-arm64 \
  -DBUILD_OS=Linux -DBUILD_ARCH=arm64 -DBUILD_TYPE=release \
  -DBT_BIN_DIR=/tmp/ossl-bin-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DCMAKE_ASM_COMPILER=aarch64-linux-gnu-gcc
cmake --build /tmp/build-ossl-arm64 --target openssl -j8
```

`BT_BIN_DIR` is required; otherwise the standalone build writes `libopenssl.a`
to `//bin/...`.

For architectures without a local cross compiler, check that every file listed
in `cmake/<target>.cmake` exists.

## 9. Generation rules

### 9.1 Headers

- Shared headers come from `build/linux_x64/include` and
  `build/linux_x64/providers/common/include`.
- Copy the portable replacements over the per-target output:

  | File | Source |
  | --- | --- |
  | `include/openssl/configuration.h` | generated per target, plus the `__APPLE__`, `OPENSSL_NO_AFALGENG` and BN word-size blocks |
  | `include/crypto/dso_conf.h` | `tools/config/dso_conf.h` |
  | `include/buildinf.h` | `tools/config/buildinf.h` |

- Copy headers that the C sources include with quotes back next to them:
  `crypto/asn1/charmap.h`, `crypto/bn/bn_prime.h`, `crypto/conf/conf_def.h`,
  `crypto/objects/obj_dat.h`, `crypto/objects/obj_xref.h`, `crypto/sslerr.h`.
  Do not copy `crypto/buildinf.h`.

### 9.2 Sources and assembly

- Place generated `.c` and `.inc` files at their original source path, not under
  `gen/<target>/`, so relative includes keep working.
- Copy hand-written `.S` files into `src/` with the other sources.
- Unix targets: write `.s`/`.S` to `src/<dir>/gen/<target>/`.
- `VC-WIN64A`: write `.asm`. `VC-WIN64ARM`: no assembly.
- `VC-WIN32`: generate `.S`, preprocess it to `.asm` and keep only the `.asm`.
  Move indented `#` directives to column 0 first, keep `-traditional-cpp` so
  the assembler spacing survives, and pass `-U__CET__`: `cl` does not define
  it, so the CET prologue stays out of the output.
- riscv64: expand `zext.w` to `slli`/`srli`, define `vlenb` as `0xC22`, and
  rewrite `jal ra,<global>` as `call <global>`; the direct jump only reaches
  ±1 MiB, which a large shared library exceeds (`fixRiscv64Asm()`).
- Only list files that exist; report a missing file instead of emitting it into
  `cmake/<target>.cmake`.

### 9.3 Definitions

Copy the per-target `-D` flags found in the Makefile recipes into the
`add_definitions()` block of `cmake/<target>.cmake`, preferring the recipe that
contains `implementations/include`, then the `-DAES_ASM` form, then
`-DSTATIC_LEGACY`.

Mirror new include directories in `CMakeLists.txt`.

## 10. fibjs compatibility checklist

Every entry must hold after a version bump:

| File | Requirement |
| --- | --- |
| `crypto/KeyObject/bls_prov.cpp` | `fibjs_bls` provider with keymgmt, signature (`sign`/`verify`/`digest_sign`/`digest_verify`) and keyexch |
| `include/crypto_util.h` | `pkey_is_sm2/ec/ec_or_sm2/rsa/rsa_pss/dsa/dh`, `is_okp_pkey`, `pkey_curve_name`, `pkey_same_type` |
| `KeyObject*.cpp` | provider keys: identify with `EVP_PKEY_is_a()`, read parameters with `EVP_PKEY_get_bn_param()`/`EVP_PKEY_get_octet_string_param()`, create raw keys with the `_ex` constructors |
| `KeyObject_priv.cpp`, `KeyObject_pub.cpp` | raw/JWK export for every key type; `sec1` returns `ERR_OSSL_UNSUPPORTED` for provider keys; BLS rejects `pem`/`der` |
| `generateKeyPair.cpp` | `EVP_PKEY_CTX_new_from_name()` for provider key types |
| `sign.cpp` | provider type predicates; `ERR_clear_error()` after an expected verification failure |
| `crypto/crypto.cpp` | `openssl_error()` drains the queue and reports the newest entry |
| `bbs/args.h` | `EVP_PKEY_is_a(key, "Bls12381G2")` |
| `tls.cpp` | register the `fibjs_bls` provider |
| `X509Certificate.cpp`, `X509CertificateRequest.cpp` | `ASN1_STRING_get0_data()`/`ASN1_STRING_length()`, `const` X509 accessors, `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` for hostname and email checks |
| `tls/TLSSocket.cpp` | `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` on the verification parameters |
| `tls/SecureContext.cpp` | `TLS_DEFAULT_CIPHERSUITES` plus `TLS_SM4_GCM_SM3`/`TLS_SM4_CCM_SM3`; `enable_sm2()` sets TLS 1.3 and `curveSM2` |
| `rtc/RTCListener.cpp` | cast the `const` subject name |
| `Digest.cpp`, `hash.cpp` | `EVP_DigestFinalXOF()` for XOF digests |
| `test/crypto/_helpers.js` | SM2 fixtures regenerated from the new implementation |
| `test/crypto/sign_test.js` | SM2 keygen, JWK, PEM, raw and CSR cases |
| `test/crypto/ecdh_test.js` | BLS G1/G2 key exchange cases |
| `test/tls/tls_test.js` | RFC 8998 negotiation and the TLS 1.2 rejection case |

## 11. Test

```sh
bin/Linux_x64_release/fibjs test/crypto/sign_test.js
bin/Linux_x64_release/fibjs test/crypto/ecdh_test.js
bin/Linux_x64_release/fibjs test/crypto/x509_test.js
bin/Linux_x64_release/fibjs test/crypto/cipher_test.js
bin/Linux_x64_release/fibjs test/tls/tls_test.js
```

## 12. Troubleshooting

| Symptom | Action |
| --- | --- |
| `git apply` reports a context mismatch | Regenerate `patches/local.patch` against the new source tree |
| `cmake/<target>.cmake` lists a missing file | Check the target extraction rules in `unixGeneratedTargets()`, `parseNmake()`, `copyGenerated()` and `copySourceFiles()` |
| Generation fails with a shell syntax error on Windows targets | Extend `isWindowsOnlyRecipeLine()` and keep path separators converted to `/` |
| Windows `Configure` fails | Set `CONFIGURE_INSIST=1` and provide `nasm` on `PATH`; `gen.js` does both |
| `Nothing to be done for 'build_generated'` | Expected; `gen.js` removes `build/<target>` first |
| NASM reports `label or instruction expected at start of line` | The ia32 `.S` was preprocessed without evaluating its directives; regenerate with the Windows ia32 rule above |
| Standalone build fails on `//bin/Linux_x64_release` | Pass `-DBT_BIN_DIR=<dir>` |
