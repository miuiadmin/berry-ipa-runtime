# Berry IPA Runtime Versioning, Release Signing & Publishing

## 1. Version Scheme (SemVer 2.0.0: `MAJOR.MINOR.PATCH[-beta.N]`)

- **Single source of truth**: repository root [`VERSION`](../VERSION) (current: `0.1.1-beta.5`).
- 遵循 [Semantic Versioning 2.0.0](https://semver.org/)：
  - `MAJOR`：正式 1.0 之前保持 `0`（半成品阶段）。
  - `MINOR`：有新增功能 / 里程碑时 +1（`0.1.x` → `0.2.0-beta.1`）。
  - `PATCH`：修复版本 / 小迭代时 +1（`0.1.1` → `0.1.2`）。
  - `-beta.N`：面向某个目标版本的**第 N 个 beta 预发布**（`N` 从 1 开始按整数递增：`0.1.1-beta.1` → `0.1.1-beta.2` → … → `0.1.1-beta.10`）。
  - 稳定版去掉预发布后缀：`0.1.1`；SemVer 优先级顺序：`0.1.1-beta.1 < 0.1.1-beta.2 < 0.1.1-beta.10 < 0.1.1 < 0.1.2-beta.1`。
  - 需要构建元数据时才在 `+` 后追加（不参与优先级）：`0.1.1-beta.1+build.1000`。
- `android/app/build.gradle.kts` 读取 `VERSION`：
  - `versionName` 原样等于 `VERSION`；
  - `versionCode = major*1_000_000_000 + minor*10_000_000 + patch*10_000 + (beta.N 的 N；稳定版为 9999)`，与版本名独立且严格单调（例：`0.1.1-beta.1` → `10,010,001`；`0.1.1` → `10,019,999`；`0.1.1-beta.10` → `10,010,010`），始终高于历史版本码（`v0.1.0000-beta` 为 `2,000,000`，旧 `1.4.0` 为 `10400`）。
- `bir_runtime_version()` in `core/ipa/ipa_bundle.cc` must return the exact same string; CI (`ci.yml`) and `release.yml` fail if `VERSION` and `bir_runtime_version()` diverge, and the Android job additionally checks the packaged APK `versionName` via `aapt2`.
- `tests/test_core_unit.cc` asserts `bir_runtime_version() == "0.1.1-beta.5"` in the completeness gates.
- 应用内更新 `UpdateChecker.isNewer` 按 SemVer 2.0.0 §11 完整比较（数字字段数值比较、稳定版 > 预发布、`beta.N` 中 N 数值比较，而非字符串比较）。
- Git tag: `v<VERSION>` (e.g. `v0.1.1-beta.1`). The Release workflow fails if the pushed tag does not equal `v` + `VERSION`.

### Bumping the version

1. 更新 `VERSION`：
   - 同一目标版本再发 beta：`0.1.1-beta.1` → `0.1.1-beta.2`（N 为整数递增）；
   - 新修复迭代：`0.1.1` → `0.1.2-beta.1`（或 `0.1.2`）；
   - 新功能迭代：`0.1.x` → `0.2.0-beta.1`；
   - beta 转稳定：`0.1.1-beta.N` → `0.1.1`。
2. Update the `return "..."` string in `core/ipa/ipa_bundle.cc`.
3. Update version assertions in `tests/test_core_unit.cc` (search for the previous string).
4. Optional: add `docs/v<version>-release-notes.md`; the Release workflow picks it up automatically.
5. Commit, push, wait for CI 3/3 green, then tag `v<version>` and push the tag.

## 2. Permanent Release Signing Keystore

| Item | Value |
|---|---|
| Keystore file | **Not committed**. Stored in the private repo `miuiadmin/berry-android-signing`; local `~/.berry-keys/berry-android/berry-release.p12`; CI materializes it from `BERRY_KEYSTORE_BASE64` into `android/app/keystore/berry-release.p12` |
| Key alias | `berry-release` |
| Store password | kept in the private signing repo / `~/.berry-keys/berry-android/password.txt`; passed via `BERRY_KEYSTORE_PASSWORD` |
| Key password | `berry-ipa-runtime` (override via env `BERRY_KEY_PASSWORD`) |
| Key algorithm | RSA 4096, self-signed, validity 36,500 days |
| Certificate DN | `CN=Berry IPA Runtime, OU=Release, O=Berry IPA Runtime, L=Local, ST=Local, C=CN` |
| Certificate SHA-256 fingerprint | `1B:99:4E:58:A0:33:FC:62:C5:02:55:F5:42:B5:60:18:AF:A4:1C:AD:4A:CC:7E:1B:E4:E6:E6:68:85:2D:36:8F` |
| Fingerprint file (CI gate) | `android/app/keystore/berry-release.sha256` → `45f23f2ecbdb7b7829f25ac2d48763d67d1546b8f798f0a3843e84ff7a055a39` |

- **Both `debug` and `release` build types** are signed with this permanent key (`signingConfigs.release`), so the published APK, CI artifacts and local builds share one stable signature. That keeps in-app self-update (`UpdateChecker.installApk` → system package installer) able to install over an existing installation.
- **Fingerprint gate**: `ci.yml` (job `android-shell-apk`) and `release.yml` run
  `apksigner verify --print-certs` and fail unless the APK signing certificate SHA-256 equals
  `android/app/keystore/berry-release.sha256`.
- To inspect locally:
  ```bash
  keytool -list -v -keystore "$HOME/.berry-keys/berry-android/berry-release.p12" -storetype PKCS12 -storepass "$(cat "$HOME/.berry-keys/berry-android/password.txt")"
  ```
- Rotation is a breaking change for self-update (Android rejects an update signed with a different key); the fingerprint file, this document and the CI gate must be updated together.

## 3. In-App Updater Wiring

- Repository constant: `UpdateChecker.REPO = "miuiadmin/berry-ipa-runtime"`.
- Latest release lookup: `GET https://api.github.com/repos/miuiadmin/berry-ipa-runtime/releases/latest`, first `.apk` asset is downloaded.
- Download directory: `Context.filesDir/updates/berry-ipa-runtime-<version>.apk`, shared through `FileProvider` authority `${applicationId}.fileprovider` (`com.berry.ipa.runtime.fileprovider`) declared in `AndroidManifest.xml` with `res/xml/file_paths.xml` (`<files-path name="updates" path="updates/" />`).
- Permissions: `INTERNET` (release check / download) and `REQUEST_INSTALL_PACKAGES` (system installer hand-off).
- `android/app/src/main/res/values/strings.xml` (Simplified Chinese default) plus `values-zh-rCN`, `values-zh-rTW`, `values-en` must stay key- and placeholder-identical.

## 4. Release Checklist

1. `VERSION`, `core/ipa/ipa_bundle.cc`, `tests/test_core_unit.cc` all carry the same version string.
2. Local host verification (macOS): compile all `core/**/*.cc` + `tests/test_core_unit.cc` with `-std=c++20 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti`, run the binary and confirm the `ALL 105 M29 v0.1.1-beta.5 ... PASSED!` line; `bir --version` prints `0.1.1-beta.5`.
3. Push to `main`, wait for CI run to finish **3/3 green** (`core-cpp-tests`, `runtime-arm64`, `android-shell-apk`).
4. `git tag -a v<version> -m "..." && git push origin v<version>`.
5. Wait for the `Release` workflow to complete and confirm with `gh release view v<version>`.
