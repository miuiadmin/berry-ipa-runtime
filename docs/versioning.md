# Berry IPA Runtime Versioning, Release Signing & Publishing

## 1. Version Scheme (`0.0.XXXX-beta`)

- **Single source of truth**: repository root [`VERSION`](../VERSION) (current: `0.0.1000-beta`).
- Format: `<major>.<minor>.<build>-beta`, where `<build>` is a **4-digit build counter (0000–1000)**. It counts upward and only carries into `<minor>` after reaching `1000` (e.g. `0.0.1000-beta` → `0.1.0000-beta`).
- `android/app/build.gradle.kts` reads `VERSION` at configuration time:
  - `versionName = 0.0.<build>-beta`
  - `versionCode = major * 100_000_000 + minor * 2_000_000 + build * 1000` (e.g. `0.0.1000-beta` → `1,000,000`, always greater than the legacy `1.x` codes like `10400` for `1.4.0`; `0.1.0000-beta` → `2,000,000`, strictly monotonic).
- `bir_runtime_version()` in `core/ipa/ipa_bundle.cc` must return the exact same string; CI (`ci.yml`) and `release.yml` fail if `VERSION` and `bir_runtime_version()` diverge, and the Android job additionally checks the packaged APK `versionName` via `aapt2`.
- `tests/test_core_unit.cc` asserts `bir_runtime_version() == "0.0.1000-beta"` in the completeness gates.
- Git tag: `v<VERSION>` (e.g. `v0.0.1000-beta`). The Release workflow fails if the pushed tag does not equal `v` + `VERSION`.

### Bumping the version

1. Update `VERSION`: if `<build> < 1000`, increment it (`0.0.0999-beta` → `0.0.1000-beta`); if `<build> == 1000`, carry into minor (`0.0.1000-beta` → `0.1.0000-beta`).
2. Update the `return "..."` string in `core/ipa/ipa_bundle.cc`.
3. Update version assertions in `tests/test_core_unit.cc` (search for the previous string).
4. Optional: add `docs/v<version>-release-notes.md`; the Release workflow picks it up automatically.
5. Commit, push, wait for CI 3/3 green, then tag `v<version>` and push the tag.

## 2. Permanent Release Signing Keystore

| Item | Value |
|---|---|
| Keystore file | `android/app/keystore/berry-release.p12` (PKCS12, committed so every CI/local build is signed with the same key) |
| Key alias | `berry-release` |
| Store password | `berry-ipa-runtime` (override via env `BERRY_KEYSTORE_PASSWORD`) |
| Key password | `berry-ipa-runtime` (override via env `BERRY_KEY_PASSWORD`) |
| Key algorithm | RSA 4096, self-signed, validity 36,500 days |
| Certificate DN | `CN=Berry IPA Runtime, OU=Release, O=Berry IPA Runtime, L=Local, ST=Local, C=CN` |
| Certificate SHA-256 fingerprint | `1B:99:4E:58:A0:33:FC:62:C5:02:55:F5:42:B5:60:18:AF:A4:1C:AD:4A:CC:7E:1B:E4:E6:E6:68:85:2D:36:8F` |
| Fingerprint file (CI gate) | `android/app/keystore/berry-release.sha256` → `1b994e58a033fc62c50255f542b56018afa41cad4acc7e1be4e6e668852d368f` |

- **Both `debug` and `release` build types** are signed with this permanent key (`signingConfigs.release`), so the published APK, CI artifacts and local builds share one stable signature. That keeps in-app self-update (`UpdateChecker.installApk` → system package installer) able to install over an existing installation.
- **Fingerprint gate**: `ci.yml` (job `android-shell-apk`) and `release.yml` run
  `apksigner verify --print-certs` and fail unless the APK signing certificate SHA-256 equals
  `android/app/keystore/berry-release.sha256`.
- To inspect locally:
  ```bash
  keytool -list -v -keystore android/app/keystore/berry-release.p12 -storepass berry-ipa-runtime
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
2. Local host verification (macOS): compile all `core/**/*.cc` + `tests/test_core_unit.cc` with `-std=c++20 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti`, run the binary and confirm the `ALL 99 M27 v0.0.1000-beta ... PASSED!` line; `bir --version` prints `0.0.1000-beta`.
3. Push to `main`, wait for CI run to finish **3/3 green** (`core-cpp-tests`, `runtime-arm64`, `android-shell-apk`).
4. `git tag -a v<version> -m "..." && git push origin v<version>`.
5. Wait for the `Release` workflow to complete and confirm with `gh release view v<version>`.
