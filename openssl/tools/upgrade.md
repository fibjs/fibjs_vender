# OpenSSL 升级手册

本目录（`vender/openssl/tools`）只放**生成工具**，不是 OpenSSL 的构建入口。
`vender/openssl/{include,src,cmake}` 是由这些工具从一份干净的 OpenSSL
源码树里“剪裁”出来的快照，fibjs 的 CMake 直接编译这份快照。

- 当前快照版本：**OpenSSL 4.1.0**（2026-10-23 发布）
- 上一次升级记录：3.6.5 → 4.1.0（2026-12）；3.3.1 → 3.6.5（2026-12）
- 快速入口：`fibjs tools/gen.js`（或 `node tools/gen.js`）

---

## 1. 快照里有什么

| 目录 | 内容 | 说明 |
| --- | --- | --- |
| `include/` | 公共头 + 内部头 + 生成头 | 所有平台共用一份 |
| `src/crypto`、`src/providers`、`src/ssl` | 需要参与编译的 `.c/.h/.inc` | 从上游 `crypto/providers/ssl` 复制 |
| `src/**/gen/<target>/` | perlasm 生成的汇编 | 每个目标一份（`.s`/`.S`/`.asm`） |
| `cmake/<target>.cmake` | 每个目标的源文件列表和 `-D` 宏 | 由 Makefile/nmake 的对象规则推导 |
| `patches/` | 本地补丁 | `series` 决定哪些会被 `gen.js` 应用 |

不放进快照的内容：`apps/`、`test/`、`engines/`、`doc/`、`fips/` 源码、
`Configure`、`Makefile`、`.o` 等。所以构建 fibjs 时不需要 Perl，也不需要
在目标平台上跑 OpenSSL 的 Configure。

`CMakeLists.txt` 根据 `BUILD_OS`/`BUILD_ARCH` 选择 `cmake/<target>.cmake`，
再用 `vender/build_tools` 的 `Library.cmake` 编译成静态库。

---

## 2. 为什么可以“只生成、不编译”

旧流程在 Docker/Windows/macOS 上执行 `make build_libs` / `nmake build_libs`，
产生几千个 `.o`，只为得到几十个 `.s`、几十个生成头文件和生成 `.c`。实际上
OpenSSL 的构建系统已经把“生成”和“编译”分开了：

1. `Configure <target> [options]`：只写 `Makefile` 和
   `include/openssl/configuration.h`，不编译。
2. `make build_generated`：生成 `include/openssl/*.h`、`include/crypto/*.h`
   等 `GENERATED_MANDATORY` 文件。
3. 生成 `.c/.h/.inc` 的规则（`dofile.pl`、`file-from-stdout.pl`）是独立目标：
   - `providers/common/include/prov/der_*.h`
   - `providers/common/der/der_*_gen.c`
   - `providers/implementations/**/*.c`（3.6 新增的参数解码器）
   - 各目录的 `*.inc`
4. perlasm 规则也是独立目标，例如：

   ```make
   crypto/aes/aes-x86_64.s: crypto/aes/asm/aes-x86_64.pl
           CC="$(CC)" $(PERL) crypto/aes/asm/aes-x86_64.pl "$(PERLASM_SCHEME)" ... $@
   ```

   把这些 `.s/.S/.asm` 目标直接交给 `make` 即可，不需要先编译任何 C。

`gen.js` 就是这么做的：

```text
Configure → make build_generated → make <所有生成 .c/.h/.inc 目标> → make <所有 .s/.S 目标>
```

实测：13 个目标全部生成约 **2.5 分钟**；过去全量交叉编译需要数小时。

Windows 目标没有可用的 `make`，`gen.js` 会直接解析生成的 `makefile`（nmake
格式），把里面的 Perl 命令逐条执行：

- `VC-WIN64A`：perlasm 直接输出 `.asm`（NASM 语法）。
- `VC-WIN32`：perlasm 输出 `.S`，再用 `gcc -E -P -traditional-cpp
  -D__ASSEMBLER__` 预处理成 `.asm`（等价于 MSVC 的 `cl /EP`）。
- `VC-WIN64-ARM`：OpenSSL 不启用汇编，只生成 C/头文件。

因此 Windows 的汇编也可以在 Linux 上生成，不依赖 MSVC。

---

## 3. 准备

| 依赖 | 用途 | 备注 |
| --- | --- | --- |
| Perl | Configure / perlasm / dofile | OpenSSL 官方要求 |
| C 编译器 | perlasm 探测 GNU as / clang 版本 | 交叉编译器存在时优先用交叉编译器；否则用 `cc` |
| NASM | 仅 VC-* 目标 Configure 检查 | 没有时 `gen.js` 会在 `build/tools/nasm` 放一个只回答 `-v` 的假程序 |
| fibjs 或 Node.js | 运行 `gen.js` | 两者都支持 `child_process.spawnSync` |
| git | 应用补丁 | `git apply` 可脱离仓库使用 |

下载源码（版本号要与 `tools/targets.json` 里的 `version` 一致）：

```sh
cd vender/openssl
mkdir -p build
curl -L -o build/openssl-4.1.0.tar.gz \
  https://github.com/openssl/openssl/releases/download/openssl-4.1.0/openssl-4.1.0.tar.gz
echo "50c17baf54cb008f6ce42d50deb4b28050a1aad711636cabd4b241c7e90cc2fd  build/openssl-4.1.0.tar.gz" | sha256sum -c
tar xzf build/openssl-4.1.0.tar.gz -C build/
```

> `build/` 已在 `vender/openssl/.gitignore` 中忽略。

---

## 4. 升级步骤

### 4.1 修改版本号

编辑 `tools/targets.json`：

```json
{
  "version": "4.1.0",
  "targets": [ ... ]
}
```

如果新版本改了 Configure 目标名或新增了架构，同步修改 `targets` 里的
`configure`/`cc_prefix`。

### 4.2 处理补丁

- 常规本地补丁写在 `patches/` 下，并在 `patches/series` 中列出（一行一个）。
- `gen.js` 在复制完快照后，从 `vender/` 目录执行
  `git apply -p1 --whitespace=nowarn`。
- 补丁路径以 `openssl/...` 开头，例如
  `a/openssl/src/crypto/ec/curve25519.c`。
- 当前 `series` 只有 `local.patch`。SM2 的旧 TLS 补丁已经删除，4.1 原生支持
  RFC 8998，不再需要 `sm2_tls_support.patch`。

### 4.3 生成快照

```sh
cd vender/openssl
# 用已构建的 fibjs 运行
../../bin/Linux_x64_release/fibjs tools/gen.js
# 或者用 Node
node tools/gen.js
```

常用参数：

| 参数 | 说明 |
| --- | --- |
| `--src <dir>` | 指定源码树，默认 `build/openssl-<version>` |
| `--version <ver>` | 覆盖 `targets.json` 中的版本号 |
| `--targets a,b` | 只处理指定目标；`linux_x64` 仍会生成（共享头文件来自它） |
| `--jobs <n>` | `make -j` 的并发数，默认 CPU 核数 |
| `--skip-generation` | 复用 `build/<target>`，只重新复制/打补丁/写 cmake |
| `--no-patch` | 跳过 `patches/series` |

`--skip-generation` 适合只改了补丁或 `gen.js` 复制逻辑的时候，几秒钟完成。

### 4.4 检查生成结果

```sh
grep OPENSSL_VERSION_STR include/openssl/opensslv.h
find src -path '*/gen/*' -type f | wc -l
git status --short | head
```

### 4.5 构建验证

先验证本机 x64：

```sh
cmake -S vender/openssl -B /tmp/build-ossl \
  -DBUILD_OS=Linux -DBUILD_ARCH=x64 -DBUILD_TYPE=release \
  -DBT_BIN_DIR=/tmp/ossl-bin -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/build-ossl --target openssl -j8
```

交叉架构（示例 arm64）：

```sh
cmake -S vender/openssl -B /tmp/build-ossl-arm64 \
  -DBUILD_OS=Linux -DBUILD_ARCH=arm64 -DBUILD_TYPE=release \
  -DBT_BIN_DIR=/tmp/ossl-bin-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DCMAKE_ASM_COMPILER=aarch64-linux-gnu-gcc
cmake --build /tmp/build-ossl-arm64 --target openssl -j8
```

必须设置 `BT_BIN_DIR`，否则独立构建会把 `libopenssl.a` 写到 `//bin/...`。

本机没有的交叉编译器（例如 loong64）至少要确认 `cmake/<target>.cmake` 里
的每个文件都存在；`gen.js` 写列表前已经做过一次存在性检查。

---

## 5. 目录与生成规则细节

### 5.1 生成头文件

- 共享头来自 `build/linux_x64/include` 和
  `build/linux_x64/providers/common/include`（`prov/der_*.h`）。
- 4.1 把 `crypto/bn_conf.h` 并入了 `openssl/configuration.h`，快照里不再有
  `include/crypto/bn_conf.h`，也不需要 `tools/config/bn_conf.h`。
- 4.1 还会在 C 源码旁边生成头文件，并且用引号 include：
  `crypto/asn1/charmap.h`、`crypto/bn/bn_prime.h`、
  `crypto/conf/conf_def.h`、`crypto/objects/obj_dat.h`、
  `crypto/objects/obj_xref.h`、`crypto/sslerr.h`。`gen.js` 把它们复制回
  `src/crypto/...` 的原路径；其中 `crypto/buildinf.h` 不复制，否则会遮住
  可移植的 `include/buildinf.h`。
- 每个目标生成的头都会复制一遍；`openssl/configuration.h` 和
  `crypto/dso_conf.h` 跳过，最后用可移植版本覆盖：

  | 文件 | 处理 |
  | --- | --- |
  | `include/openssl/configuration.h` | 基于 linux_x64 的生成结果，加入 `#ifdef __APPLE__` 的 `OPENSSL_SYS_MACOSX`、`OPENSSL_NO_AFALGENG`，并把 BN 字长块改成按 `_WIN64`/`__i386__`/`__arm__` 选择 |
  | `include/crypto/dso_conf.h` | 模板 `tools/config/dso_conf.h` |
  | `include/buildinf.h` | 模板 `tools/config/buildinf.h`（空的平台/编译参数） |

  原因：一份头文件要同时服务 Linux/macOS/Windows/32/64 位。

### 5.2 生成 C、`.inc` 和 `.S`

- 3.6 起，很多参数解码器是 `*.c.in` 生成的。它们与平台无关，`gen.js` 把
  它们放在**原来的源码路径**（例如
  `src/providers/implementations/kdfs/hkdf.c`），而不是 `gen/<target>/`。
  这样文件里的 `#include "ciphercommon_local.h"` 等相对 include 仍然有效。
- 生成 `.inc` 同理，放在源码树中的原路径。
- 4.1 有少数手写的 `.S` 源文件（例如 ppc64le 的 ML-DSA/ML-KEM 内核）直接
  参与编译。`copySourceFiles()` 会连同 `.c/.h/.inc` 一起复制到 `src/`。
- 不同目标生成的内容只差 `Generated by ...` 注释；`gen.js` 会做归一化比较，
  如果将来某版本出现真正不一致，会打印 warning。

### 5.3 汇编

- Unix 目标：`.s`/`.S` 放到 `src/<原目录>/gen/<target>/`。
- Windows x64：`.asm` 放到同样位置。
- Windows ia32：`.S` 先生成，再预处理成 `.asm`，只复制 `.asm`。
- Windows arm64：没有汇编。
- riscv64：4.1 的 SM2 汇编用了 `zext.w`（Zba 扩展），向量 SHA-512/SM3
  用了 `vlenb` CSR。旧 binutils（如 2.34）不认这两个写法，
  `gen.js` 的 `fixRiscv64Asm()` 会把 `zext.w` 展开成 `slli`+`srli`，并在文件
  头补 `.equ vlenb, 0xC22`。新工具链也能接受这些等价写法。
- `cmake/<target>.cmake` 只引用实际存在的文件；生成列表时如果缺文件会直接
  报错，避免“少一个 .s，链接时才炸”。

### 5.4 宏定义

`cmake/<target>.cmake` 末尾的 `add_definitions(...)` 从 Makefile 的编译规则
里提取，优先级：

1. `implementations/include ... -D... $(LIB_CFLAGS)`（x86_64 等）
2. `-DAES_ASM -D...`（其他架构）
3. 兜底 `-DSTATIC_LEGACY`

`CMakeLists.txt` 里的 `include_directories` 对应 OpenSSL 编译命令里的
`-I` 路径；新增源文件目录时需要同步补上。

---

## 6. 本地补丁（`patches/local.patch`）

4.1 的 `local.patch` 只剩两处：

| 文件 | 修改 | 原因 |
| --- | --- | --- |
| `crypto/ec/curve25519.c` | 追加 `ossl_x25519_private_from_ed25519` / `ossl_x25519_public_from_ed25519` | fibjs `crypto_util.h` 需要从 Ed25519 密钥推导 X25519 |
| `providers/implementations/keymgmt/mac_legacy_kmgmt.c` | 空 key 至少分配 1 字节 | `OPENSSL_secure_malloc(0)` 可能返回 NULL，导致空 key 被当成失败 |

已经**删除**的补丁：

- `include/crypto/ecx.h` 的 `MAX_KEYLEN 57 → 96`：BLS 改用 provider 后不再
  使用 `ECX_KEY`，`ECX_KEY::pubkey` 不需要容纳 96 字节的 G2 公钥。
- `crypto/sm2/sm2_sign.c` 的默认用户 ID 修改：4.1 的 SM2 实现已经按标准
  处理 `id == NULL`，fibjs 的 SM2 签名/证书用例在去掉补丁后全部通过。
- `patches/sm2_tls_support.patch`：整体删除，改用 4.1 原生 RFC 8998，见第 7 节。

> 注意：删除 SM2 补丁后，SM2 相关的签名、证书和 CSR 字节会发生变化。这是
> **预期行为**：4.1 按标准处理 `id == NULL`（默认用户 ID）并输出标准 DER
> 签名，和 Node.js/标准实现一致。测试夹具（例如 `_helpers.js` 的 `req2`）
> 按新输出重新生成即可，不要试图恢复旧字节。

已经**不需要**的旧补丁：

- `include/internal/refcount.h`：3.6.5 已改成 `volatile long`，不再需要
  `volatile LONG` 和去掉强制转换。
- `crypto/threads_win.c`：3.6.5 已不再使用 `_InterlockedAdd64`，不需要前置声明。

### 6.1 fibjs 侧的兼容修改（本次升级附带）

OpenSSL 4.1 的 breaking changes 需要主仓库配合，已一并修改：

| 文件 | 修改 | 原因 |
| --- | --- | --- |
| `fibjs/src/crypto/KeyObject/bls_prov.cpp`（新） | BLS12-381 G1/G2 的内置 provider：keymgmt + signature + keyexch | 4.x 删除 engine、`EVP_PKEY_meth_add0`、`EVP_PKEY_asn1_add0` |
| `fibjs/src/crypto/KeyObject/bls_eng.cpp`（删） | 旧 ENGINE 实现 | 同上 |
| `fibjs/include/crypto_util.h` | `BLS12_381_G1_NAME`/`G2_NAME`、`is_bls_pkey()`、`pkey_curve_name()`、`is_okp_pkey()`、`pkey_same_type()`；以及 `pkey_is_sm2/ec/rsa/dsa/dh()` | provider key 的 `EVP_PKEY_id()` 是 `EVP_PKEY_NONE`，不能再用自定义 NID 判断 |
| `KeyObject.cpp` | `asymmetricKeyType` / `asymmetricKeyDetails` 用 `EVP_PKEY_is_a()` 识别；`diffieHellman` 用类型名比较 | 同上 |
| `KeyObject_json.cpp` | OKP JWK 用 `EVP_PKEY_new_raw_*_key_ex(name)`；EC/SM2 JWK 改用 `EVP_PKEY_get_bn_param()`（qx/qy/d）和 `OSSL_PKEY_PARAM_GROUP_NAME` | provider EC/SM2 key 的 `EVP_PKEY_get0_EC_KEY()` 返回 NULL |
| `KeyObject_priv.cpp` / `KeyObject_pub.cpp` | `format: "raw"` 用 `_ex` 按名字创建；私钥/公钥导出改用 OSSL params；sec1 导出对 provider key 返回明确错误而不是崩溃 | 同上 |
| `generateKeyPair.cpp` | OKP keygen 用 `EVP_PKEY_CTX_new_from_name()` | BLS 没有可解析的 legacy NID |
| `bbs/args.h` | BBS 用 `EVP_PKEY_is_a(key, "Bls12381G2")` 检查 | 同上 |
| `tls.cpp` | `init_blst_eng()` → `init_bls_provider()`，注册 `fibjs_bls` provider | engine 入口已删 |
| `X509Certificate.cpp` / `X509CertificateRequest.cpp` | `ASN1_STRING` 改用 `ASN1_STRING_get0_data()`/`ASN1_STRING_length()`；`X509_NAME`/`X509_EXTENSION` 改用 `const`；SM2 的默认摘要用 `pkey_is_sm2()` 判断 | 4.1 把 `ASN1_STRING` 变成不透明类型，X509 访问器 const 化 |
| `X509Certificate.cpp` | `checkHost()`/`checkEmail()` 默认加 `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` | 4.1 默认不再查 subject CN/emailAddress |
| `rtc/RTCListener.cpp` | `X509_get_subject_name()` 返回值 `const_cast` | 同上 |
| `tls/TLSSocket.cpp` | 设置 `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` | 4.1 默认不再查 CN；旧证书没有 SAN 时保持 3.x 行为 |
| `tls/SecureContext.cpp` | 所有 context 追加 `TLS_SM4_GCM_SM3`/`TLS_SM4_CCM_SM3`；检测到 SM2 证书/私钥时强制 TLS 1.3 + `curveSM2` | 4.1 的 RFC 8998 套件不是默认套件 |
| `test/crypto/sign_test.js` | 新增 SM2 生成/JWK/PEM/raw/CSR 用例 | 覆盖 4.1 标准化后的 SM2 行为 |
| `test/crypto/ecdh_test.js` | 新增 BLS G1/G2 key exchange 和混合曲线拒绝用例 | 覆盖新的 provider keyexch 实现 |
| `test/crypto/_helpers.js` | 重新生成 `req2` CSR 夹具 | 4.1 输出标准 PKCS#10 CSR（version 0），旧夹具是 version 1，签名也不同 |
| `test/crypto/cipher_test.js` | 接受 `ERR_OSSL_WRONG_FINAL_BLOCK_LENGTH`、`ERR_OSSL_BAD_DECRYPT`、`ERR_OSSL_CIPHER_OPERATION_FAILED` | 4.1 provider 的错误原因字符串变化，Node.js 也按 provider 错误码对齐 |
| `test/tls/tls_test.js` | 新增 RFC 8998 的 TLS 1.3 用例和“拒绝 TLS 1.2”用例 | 旧 GmSSL TLS 1.2 方言已废弃 |

验证结果（2026-12，Linux x64）：

- `test/crypto/sign_test.js`：26 个用例通过（含 BLS 测试向量和新增 SM2）。
- `test/crypto/bbs_test.js`：58 个用例通过。
- `test/crypto/ecdh_test.js`：39 个用例通过（含 BLS key exchange）。
- `test/crypto/key_test.js`：54 个用例通过。
- `test/crypto/x509_test.js`：62 个用例通过。
- `test/crypto/hash_test.js`：44 个用例通过。
- `test/crypto/cipher_test.js`：48 个用例通过。
- `test/crypto/arguments_test.js`：20 个用例通过。
- `test/tls/tls_test.js`：239 个用例通过（含 SM2 RFC 8998）。
- 交叉构建：Linux arm64/ia32/arm/mips64/ppc64/riscv64 的 `libopenssl.a` 均
  编译通过（loong64 本机没有交叉编译器，只验证了 CMake 源列表完整性）。


---

## 7. SM2 TLS：改用 4.1 原生 RFC 8998

`patches/sm2_tls_support.patch` 已删除，`patches/series` 里不再有它。原因很
简单：OpenSSL 4.1 已经原生实现 RFC 8998，旧补丁既不完备，也没有必要继续维护。

4.1 原生支持的部分：

| 项目 | 4.1 中的定义 |
| --- | --- |
| TLS 1.3 套件 | `TLS_SM4_GCM_SM3`（`0x030000C6`）、`TLS_SM4_CCM_SM3`（`0x030000C7`） |
| 曲线 | `curveSM2`（group id 41） |
| 签名算法 | `sm2sig_sm3` |
| 证书/密钥 | SM2 证书、SM2 私钥可以直接用于 TLS 1.3 |

需要注意的默认值：

- 两个 SM4 套件带 `SSL_NOT_DEFAULT`，**不会**出现在默认 TLS 1.3 套件列表里。
- `curveSM2` 在 4.1 的默认 group 列表里是 `?curveSM2`（可选），客户端默认会
  发送；真正缺的是 SM4 套件。
- 4.1 没有 TLS 1.2 的 SM2 套件。旧的 GmSSL 方言
  `ECDHE-SM2-WITH-SM4-CBC-SM3` 不再支持，测试中的旧预期已删除。

fibjs 侧的处理（`fibjs/src/tls/SecureContext.cpp`）：

1. 所有 `SSL_CTX` 在 `init_ctx()` 里把 TLS 1.3 套件设置为
   `TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256:
   TLS_AES_128_GCM_SHA256:TLS_SM4_GCM_SM3:TLS_SM4_CCM_SM3`。
   这样普通客户端也能和 SM2 服务端握手，不会在 “no shared cipher” 阶段就
   失败。
2. 当 context 里出现 SM2 证书或 SM2 私钥时调用 `enable_sm2()`：
   - `SSL_CTX_set_min_proto_version(TLS1_3_VERSION)`；
   - `SSL_CTX_set1_groups_list("curveSM2")`。
3. 客户端在 `TLSSocket` 里用
   `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` 恢复 3.x 的 CN 回退行为（4.1 默认
   不再检查 subject CN）。

测试（`test/tls/tls_test.js` 的 `tls sm2` 组）：

- 复用通用 TLS 用例，覆盖证书签发、双向/单向校验、SNI、`createServer`、
  `tls.connect`、事件等。
- 新增 `rfc 8998` 子组：
  - 协商结果必须是 `TLSv1.3`；
  - 强制 `minVersion/maxVersion=TLSv1.2` 时必须握手失败，不能回退到旧方言。

如果将来需要兼容只支持 GmSSL TLS 1.2 方言的第三方实现，需要单独写新补丁；
不要复活旧 `sm2_tls_support.patch`，它的上下文和 4.1 差异太大。

---

## 8. 4.1 升级要点与 breaking changes

本次直接从 3.6.5 升到 **4.1.0**，主要变化和处理方式：

| 4.1 变化 | 影响 | 处理 |
| --- | --- | --- |
| 删除 ENGINE、`EVP_PKEY_meth_add0`、`EVP_PKEY_asn1_add0` | BLS 的旧 ENGINE 无法编译 | 重写为内置 provider `fibjs_bls`（`bls_prov.cpp`） |
| provider key 的 `EVP_PKEY_id()` 返回 `EVP_PKEY_NONE` | 所有用自定义 NID 判断 BLS 的代码失效 | 改用 `EVP_PKEY_is_a()` / `EVP_PKEY_get0_type_name()` |
| `EVP_PKEY_new_raw_*_key(nid)` 无法创建 provider key | BLS JWK/raw 导入失败 | 改用 `EVP_PKEY_new_raw_*_key_ex(NULL, name, ...)` |
| `EVP_PKEY_CTX_new_id(nid)` 无法解析 BLS | `generateKeyPair('Bls12381G1')` 失败 | 改用 `EVP_PKEY_CTX_new_from_name(NULL, name, NULL)` |
| 自定义 provider 的 signature 只有 `sign`/`verify` 时 `EVP_DigestSign*` 不可用 | `crypto.sign()` 走 `EVP_DigestSignInit`，报 “provider signature not supported” | 补 `digest_sign_init/update/final` 和 `digest_verify_init/update/final` |
| `ASN1_STRING` 变成不透明类型 | `X509Certificate.cpp` 直接读 `->data`/`->length` 编译失败 | 改用 `ASN1_STRING_get0_data()`/`ASN1_STRING_length()` |
| `X509_get_subject_name()`、`X509_get_ext()` 等返回 `const` | X509/RTC 代码编译失败 | 局部变量改 `const`，确需修改时 `const_cast` |
| `X509_check_host` 默认不再查 subject CN | 只有 CN、没有 SAN 的旧证书全部 hostname mismatch | 在 `TLSSocket` 设置 `X509_CHECK_FLAG_ALWAYS_CHECK_SUBJECT` |
| `crypto/bn_conf.h` 并入 `openssl/configuration.h` | 生成器仍找 `bn_conf.h` 会失败 | 删除 `tools/config/bn_conf.h` 和相关复制逻辑 |
| 4.1 在 C 源码旁生成 `charmap.h`、`bn_prime.h` 等 | 快照缺头文件，`a_strex.c` 编译失败 | `copyGenerated()` 增加生成 `.h` 的复制 |
| ppc64le 的 ML-DSA/ML-KEM 使用手写 `.S` | 快照缺 `.S`，CMake 列表指向不存在的文件 | `copySourceFiles()` 增加 `.S` 复制 |
| Windows nmake 规则里出现 `if exist`/`attrib`，路径带反斜杠 | Unix 上重放 Windows 生成规则失败 | `generateNmake()` 跳过 Windows-only 行，并把路径分隔符转成 `/` |
| 生成的 riscv64 汇编用了 Zba 的 `zext.w` 和 RVV 的 `vlenb` | 旧 binutils（2.34）报 unrecognized opcode / unknown CSR | `fixRiscv64Asm()` 展开 `zext.w`，并补 `.equ vlenb, 0xC22` |
| 生成的头文件变成只读（`file-from-stdout.pl`） | 多目标复制时 EACCES | `copyFile()` 先 chmod 可写 |

升级到 4.x 后，`CMakeLists.txt` 不再需要 `OPENSSL_NO_STATIC_ENGINE` /
`OPENSSL_NO_CAPIENG` / `ENGINESDIR`；保留 `OPENSSL_NO_ASYNC`、
`OPENSSLDIR`、`MODULESDIR`。

---

## 9. 常见问题

**`git apply` 报 “patch does not apply”**

`patches/local.patch` 的上下文是按 4.1.0 生成的。换版本后需要重新生成补丁，
不要硬套旧 diff。

**某目标的 cmake 列表缺文件**

说明该目标的生成阶段没有产出这个文件。先确认 `gen.js` 的生成目标提取规则：

- Unix：Makefile 中以 `include/`、`crypto/`、`providers/`、`ssl/` 开头、
  带 `.in` 依赖或用 `dofile.pl` 的 `.h/.c` 规则。
- Windows：`makefile` 中同样的目标，命令里不能带 `$(CC)`。
- 4.1 还会在 C 源码旁生成 `.h`（`charmap.h`、`bn_prime.h` 等），以及直接
  编译手写 `.S`；这两类文件由 `copyGenerated()` / `copySourceFiles()` 复制。

如果新版本引入了新的生成方式，更新 `unixGeneratedTargets()` /
`parseNmake()` / `copyGenerated()`。

**Windows 生成阶段报 `bash: syntax error`**

4.1 的 nmake 规则里加入了 `if exist ... attrib ...`、`attrib +r` 这类
Windows-only 命令。`gen.js` 在非 Windows 上会跳过这些行；路径里的反斜杠
也会转成 `/`。如果新版本又加了别的 Windows 命令，扩充
`isWindowsOnlyRecipeLine()`。

**Windows Configure 失败**

`VC-*` 目标要求 Windows 风格路径的 Perl，Linux/macOS 上需要
`CONFIGURE_INSIST=1`（`gen.js` 已自动设置），并且 PATH 里要有 `nasm`
（没有时自动放一个假的，只用于版本检查）。

**`make: Nothing to be done for 'build_generated'`**

正常。目标已经是新生成的；`gen.js` 每次都会先删除 `build/<target>`。

**独立构建报 `//bin/Linux_x64_release` 不存在**

没有把 `build_tools` 的 `BT_BIN_DIR` 传进来。按第 4.5 节加
`-DBT_BIN_DIR=/tmp/ossl-bin`。

**汇编数量与旧版本不同**

每个版本的 perlasm 输出数量会变化（4.1 新增 ML-KEM/ML-DSA/SLH-DSA，
x64 的汇编条目与 3.6.5 也不同）。以 `cmake/<target>.cmake` 和实际构建
结果为准。

---

## 10. 升级记录

| 日期 | 版本 | 说明 |
| --- | --- | --- |
| 2026-12 | 4.1.0 | BLS 从 ENGINE 迁移到内置 provider；删除 SM2 本地补丁和旧 SM2 TLS 补丁，改用原生 RFC 8998；生成器适配 `bn_conf.h` 合并、源码旁生成头、手写 `.S`、只读生成文件、Windows nmake Windows-only 命令；fibjs 适配 provider key、`ASN1_STRING` 不透明、X509 const、CN 回退；x64 构建与 sign/bbs/ecdh/tls 测试通过 |
| 2026-12 | 3.6.5 | 新生成器（只生成不编译），Linux 8 架构 + Darwin 2 架构 + Windows 3 目标的汇编/头文件重生成；SM2 TLS 补丁暂缓；本机验证 x64/ia32/arm/arm64/mips64/ppc64/riscv64 构建 |
| 2024-07 | 3.3.1 | 上一次版本升级 |
