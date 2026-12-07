# Local patches for libdatachannel

Vendored version: 0.25.0.
Upstream: <https://github.com/paullouisageneau/libdatachannel>

fibjs builds libdatachannel as a static library with media and WebSocket
support disabled.

## 1. Address-resolution hints for numeric candidates

File: `src/candidate.cpp`, `Candidate::resolve()`

Upstream uses `AI_ADDRCONFIG` for all lookups. That makes `getaddrinfo()`
reject a numeric address when no non-loopback address of that family is
configured. An IPv4-only host (for example a container) then fails to resolve
`::1` even though the loopback address is up and usable.

Local change:

```cpp
hints.ai_flags = mode == ResolveMode::Simple ? AI_NUMERICHOST : AI_ADDRCONFIG;
```

`ResolveMode::Simple` is used for numeric host/service pairs, so
`AI_NUMERICHOST` is both correct and faster. Name lookups keep
`AI_ADDRCONFIG`.

History: commit `63732c486` ("adjust address resolution hints for numeric
addresses in candidate resolution").

## 2. Public static-build definitions

File: `CMakeLists.txt`

```cmake
target_compile_definitions(${lib_name} PUBLIC
    RTC_STATIC
    JUICE_STATIC
    RTC_ENABLE_MEDIA=0
    RTC_ENABLE_WEBSOCKET=0
)
```

These definitions are part of the public contract:

- `RTC_STATIC` / `JUICE_STATIC` prevent the headers from mapping the API to
  `dllimport` on Windows.
- `RTC_ENABLE_MEDIA=0` removes the media/AV1/H264 API that fibjs does not use.
- `RTC_ENABLE_WEBSOCKET=0` removes the WebSocket API.

Keep them `PUBLIC`: consumers and addons that link the target inherit them.
`fibjs/CMakeLists.txt` repeats the same list for `fibjs_core`, which compiles
against the headers without linking the vender target.

History: commit `09ad2cb06` ("export the static build definitions to
consumers").

## 3. WebRTC Direct features are upstream now

The old local patches for WebRTC Direct, fingerprint verification, and local
description validation are present in 0.25.0 and are no longer carried as local
edits. In particular:

- `Configuration::disableFingerprintVerification` exists in
  `include/rtc/configuration.hpp`.
- The direct-connection / ICE transport paths are in the upstream sources.

When upgrading, verify these features are still present before deleting the
check:

```sh
grep -R "disableFingerprintVerification" include src
grep -R "webrtc direct\|WebRtcDirect" include src
```

If they disappear, port the corresponding patches from the pre-0.25 history
(commits `588537cf7`, `6b492165a`, `bc4aec8f4`, `96cb2d503`) instead of
reverting the library.

## 4. Dependent libraries

`juice` and `usrsctp` are built from sibling directories. libdatachannel 0.25.0
is tested with the versions vendored here; if either is upgraded, rebuild the
RTC tests and re-check the local juice patches before changing them.

## Refresh checklist

1. Replace `include/`, `src/`, and `LICENSE` with the new release.
2. Re-apply patch 1 (candidate resolution).
3. Keep the `PUBLIC` compile definitions in `CMakeLists.txt`.
4. Check that the WebRTC Direct features are still upstream.
5. Build and run `fibjs test/rtc`.
