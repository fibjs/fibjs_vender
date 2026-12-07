# Vendored dependency versions

Last checked: 2026-12-07.

This file is the human-readable baseline for `vender/`. Keep it in sync when a
library is upgraded. The version was taken from the library's own version
header where one exists; otherwise the upstream release tag used to import the
snapshot is listed.

| Directory | Version | Upstream |
| --- | --- | --- |
| `ada` | 4.1.1 | https://github.com/ada-url/ada |
| `abseil` | 20240116 LTS | https://github.com/abseil/abseil-cpp |
| `blst` | 0.3.17 | https://github.com/supranational/blst |
| `boost/preprocessor` | 1.92.0 | https://github.com/boostorg/preprocessor |
| `brotli` | 1.2.1 | https://github.com/google/brotli |
| `cares` | 1.34.9 | https://github.com/c-ares/c-ares |
| `datachannel` | 0.25.0 | https://github.com/paullouisageneau/libdatachannel |
| `editline` | 2.1.0 | https://github.com/troglobit/editline |
| `ev` | 4.33 | http://dist.schmorp.de/libev/ |
| `expat` | 2.11.0 | https://github.com/libexpat/libexpat |
| `fips202` | PQClean master snapshot | https://github.com/PQClean/PQClean |
| `gtest` | 1.18.0 | https://github.com/google/googletest |
| `gumbo` | 0.10.1 | https://github.com/google/gumbo-parser |
| `juice` | 1.7.6 | https://github.com/paullouisageneau/libjuice |
| `leveldb` | 1.23 | https://github.com/google/leveldb |
| `msgpack` | c-7.0.2 (C API) | https://github.com/msgpack/msgpack-c |
| `nghttp2` | 1.71.0 | https://github.com/nghttp2/nghttp2 |
| `nlohmann` | 3.12.0 | https://github.com/nlohmann/json |
| `openssl` | 4.1.1 | https://github.com/openssl/openssl |
| `pcre2` | 10.49 | https://github.com/PCRE2Project/pcre2 |
| `snappy` | 1.3.1 | https://github.com/google/snappy |
| `sqlite` | 3.54.1 | https://sqlite.org/ |
| `unicode` | ICU 73.1 | https://github.com/unicode-org/icu |
| `unzip` | zlib 1.4 contrib/minizip | https://github.com/madler/zlib |
| `usrsctp` | 0.9.5.0 | https://github.com/sctplab/usrsctp |
| `uv` | 1.53.0 | https://github.com/libuv/libuv |
| `v8` | 13.9.210.0 | https://chromium.googlesource.com/v8/v8 |
| `webkitgtk` | 2.38.6 headers (pinned) | https://webkitgtk.org/ |
| `zlib` | 1.4 | https://github.com/madler/zlib |
| `zstd` | 1.6.0 | https://github.com/facebook/zstd |

Deliberately not updated in the 2026-12 pass:

- `v8`, `abseil` and `unicode` (ICU): coupled; update together, see
  `plans/v8-15.9-upgrade-plan-2026-12-06.md`.
- `webkitgtk`: pinned at 2.38.6. Do not upgrade it in future passes; it only
  provides compile-time headers for the Linux GUI build, and newer headers need
  a newer GLib/GIO than the build images carry.
