<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>iOS Wine for ARM64 Android (v1.0.0 GA)</strong> — a 100% pure native <strong>C++20 + ARM64 Assembly</strong> user-space compatibility layer (zero Java/JVM in <code>core/</code>) that rebuilds the iOS runtime stack to run decrypted ARM64 <code>.ipa</code> apps on Android without root, a VM, or Apple firmware.
</p>

<p align="center">
  <a href="docs/v1.0.0-release-notes.md">v1.0.0 Release Notes</a> ·
  <a href="#verified-ci--all-6-native-arm64-ci-gates">CI &amp; 6 ARM64 Gates</a> ·
  <a href="#v100-ga-clean-room-stack--subsystem-coverage-matrix-m0m21">Coverage Matrix</a> ·
  <a href="docs/architecture.md">Architecture</a> ·
  <a href="docs/ui-design.md">Material 3 UI</a> ·
  <a href="docs/building.md">Building</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">Releases</a> ·
  <a href="README.zh.md">中文文档</a>
</p>

---

## Tech Stack (Zero-Java Core + Material 3 Expressive Shell)

- **100% Pure Native C++20 + ARM64 Assembly Core (`core/`, ~95%)**: Built as `libbir_core.a` (`-fno-exceptions -fno-rtti`, 4 KB / 16 KB page-aligned) with **zero Java/JVM dependencies in `core/`**. Includes the standalone Wine-like `bir` CLI (`bir info|install|run <app.ipa|bin.macho>`), `BIR_STUB_MISSING` Wine relay stubs, Darwin ARM64 `svc #0x80` Carry-flag trapping, Objective-C 2.0 / Swift 5/6 runtimes, Live Metal → Vulkan 1.3 SPIR-V GPU pipeline, and modular iOS framework & system-library shims.
- **Material Design 3 Expressive + Monet Dynamic Color Android Shell (`android/`, ~5%)**: Thin Jetpack Compose ARM64 shell featuring **Monet Dynamic Color**, edge-to-edge layout, multi-space `FilterChip` switcher, 4-column squircle app grid, **`RuntimeDiagnosticsSheet`** (live core/Vulkan GPU telemetry, `BIR_STUB_MISSING` relay toggle, optional `dyld_shared_cache` import), and direct NDK linking to `libbir_core.a` (`ASurfaceControl` / `AHardwareBuffer` / `AAudio` / Android `SensorBridge`). See [docs/ui-design.md](docs/ui-design.md).
- **Zero-Apple-Firmware Clean-Room + Optional `dyld_shared_cache` Hybrid**: Runs decrypted `.ipa` apps out of the box with zero Apple firmware or proprietary assets in this repository, plus an optional user-supplied `dyld_shared_cache` indexer hook for complex commercial binaries.

## Verified CI & All 6 Native ARM64 CI Gates

- **99/99 C++20 Unit Tests (`bir_unit_tests`, v0.1.0000-beta)** passing cleanly under **`-Wall -Wextra -Werror`** across **x86_64 Linux**, **ARM64 Linux**, and **Android NDK 28.2 `aarch64`**.
- **All 6 Native ARM64 CI Gates** executed end-to-end under unprivileged `nobody` in native ARM64 Docker (`tests/run-arm64-docker.sh`):
  1. **Console Mach-O (`tests/gen_macho_test.py`)**: Boots a real 64-bit ARM64 Mach-O binary via `bir`, exercising ARM64 `_objc_msgSend`, `NSString`, and `NSLog`.
  2. **2-Frame Interactive `UIButton` Touch + `CgBI` (`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`)**: Packages `BerryUIKitDemo.ipa`, decodes Apple `CgBI` PNG assets, renders Frame 1, injects a synthetic `UIButton` touch callback, and verifies Frame 2 host pixels.
  3. **Modern Xcode ChainedFixups + ObjC + Super2 (`tests/gen_xcode_objc_macho.py`)**: Executes a real ARM64 Mach-O using `LC_DYLD_CHAINED_FIXUPS`, `__mod_init_func`, `__objc_classlist` small relative `method_t`, `__cfstring`, and `_objc_msgSendSuper2`.
  4. **Real Swift 5/6 Mach-O (`tests/gen_swift_macho.py`)**: Runs a real ARM64 Swift 5/6 PIE Mach-O exercising `LC_DYLD_CHAINED_FIXUPS`, `swift_once`, ARC, and Swift `String` → `NSString` → `NSLog`.
  5. **Multi-Dylib `@rpath` Mach-O (`tests/gen_dylib_e2e.py`)**: Loads a real ARM64 binary plus embedded `@rpath` dylibs with cross-image `LC_DYLD_CHAINED_FIXUPS` symbol resolution.
  6. **Live Metal → Vulkan 1.3 SPIR-V Lavapipe GPU Pipeline**: Drives live Metal command encoding through embedded SPIR-V shaders on Vulkan 1.3 (Mesa Lavapipe ICD), verifying `VkDevice`, `VkShaderModule`, `VkPipeline`, offscreen `VkRenderPass`, and staging-buffer readback pixels.

## v1.0.0 GA Clean-Room Stack & Subsystem Coverage Matrix (M0–M21+)

| Milestones | Subsystem | Directory | v1.0.0 GA Clean-Room Coverage |
|---|---|---|---|
| **M0, M17** | Core Build & Wine-like `bir` CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` static engine, `-Wall -Wextra -Werror` (x86_64 / ARM64 Linux / Android NDK 28.2 aarch64), 16 KB page alignment, `bir info` / `install` / `run <path.ipa\|path.macho>`, 99/99 unit tests + 7 ARM64 CI gates |
| **M1–M2** | IPA Pipeline & Containers | `core/ipa/` | Safe `ZipReader` (Zip-Slip & bounds checks), RFC 1951 raw `Inflate`, `bplist00` + XML `Info.plist`, Apple `CgBI` (`BGRA → RGBA` + un-premultiply) PNG decoder, Mach-O / FairPlay `cryptid` inspector, `SpaceStore` multi-space sandbox |
| **M3–M4, M15–M16, M21** | Modern Xcode Mach-O / Multi-Dylib / `libdyld` | `core/loader/` | 64-bit Mach-O & Fat Universal loader, `LC_DYLD_CHAINED_FIXUPS` (arm64 + arm64e PAC strip), `LC_DYLD_INFO_ONLY`, recursive `@rpath` multi-dylib loader, `__mod_init_func`, `libdyld` + Wine relay stubs (`BIR_STUB_MISSING`), optional `dyld_shared_cache` indexer |
| **M5, M13, M15** | Darwin XNU Kernel, `libSystem` & GCD | `core/kernel/` | ARM64 `svc #0x80` syscall dispatcher + Carry-flag signal trap, sandbox path remapping, `O_*`/`MAP_*`/`errno` ABI translation, Darwin `libSystem` ABI (`___error`, `___*_chk`, `os_unfair_lock`), Mach IPC, GCD (`libdispatch`) with Apple Blocks |
| **M6–M7, M14, M17–M20, M26** | Language Runtimes & System Libs | `core/objc/`, `core/swift/`, `core/kernel/` | ARM64 ASM `_objc_msgSend` / `_objc_msgSendSuper2`, `__objc_*` small relative `method_t` & `__cfstring`, `libobjc` Associated Objects / Swizzling / ARC Weak Table, Apple Blocks ABI, Swift 5/6 + Concurrency + mangled `String`/Collections bridge, **v1.4.0 SwiftUI→UIKit bridge (`UIHostingController`/`_UIHostingView`), Swift stdlib mangled ops + Metadata/Witness records, Swift Foundation overlay + Combine engine, Concurrency/Dispatch/`os` overlays**, `libc++abi` / `libiconv` / `libxml2` |
| **M8, M13–M14, M16, M19–M20** | Foundation, CoreData & Storage | `core/frameworks/` | Toll-free CoreFoundation; Foundation `%@`, KVC/KVO, `NSRegularExpression`, `NSPropertyListSerialization`, `NSKeyedArchiver`/Base64/`NSURLComponents`, `NSOperationQueue`, `NSProcessInfo`, Reachability/`UIPasteboard`, HTTPS/TLS + chunked `NSURLSession`, **CoreData SQLite ORM + `NSPredicate`**, hybrid `libsqlite3` |
| **M9, M14–M17, M20–M21** | CoreGraphics, Typography & UIKit | `core/frameworks/` | `CGContext` + Paths / Gradients / `CGAffineTransform`, `CoreText`/FreeType, `CoreImage`, 60Hz CoreAnimation; `UIWindow`, `UINavigationController`, `UITabBarController`, `UITableView`, `UICollectionView`, `UIScrollView`/Gestures, **Auto Layout + `UIStackView`**, `WKWebView`, core UIKit controls |
| **M10, M13, M15, M17–M18, M21** | Metal → Vulkan 1.3, OpenGL ES & Media | `core/frameworks/` | **Live Metal → Vulkan 1.3 SPIR-V** (`libvulkan.so` probe, `VkDevice`, `VkShaderModule`, `VkPipeline`, offscreen `VkRenderPass`, staging readback + software fallback), OpenGL ES 2.0/3.0 / `EAGLContext`, `AVPlayer` / CoreMedia, `CoreAudio` → `AAudio` |
| **M11, M16, M19, M21** | Security, Sensors & Commercial Kits | `core/frameworks/` | Persistent Keychain, FIPS-197 AES-128 / HMAC-SHA256 / `CC_SHA256` / `CC_MD5` / `libz`; `CoreMotion`/Haptics/`GameController` + Android `SensorBridge`; `LocalAuthentication`, `StoreKit`, `ATT`, `Photos`, `MapKit`, `CoreLocation`, `UserNotifications` |
| **M12, M16, M19** | Android Host Shell | `android/` | Thin **Material Design 3 Expressive + Monet Dynamic Color** APK shell with `RuntimeDiagnosticsSheet` and `ASurfaceControl` / `AHardwareBuffer` / `AAudio` / `SensorBridge` JNI passthrough ([docs/ui-design.md](docs/ui-design.md)) |

## Quick CLI & Downloads

```bash
bir info BerryUIKitDemo.ipa
bir install BerryUIKitDemo.ipa --space default
bir run BerryUIKitDemo.ipa
```

- **v1.0.0 GA Releases**: Download the Material 3 Android ARM64 APK, sample `BerryUIKitDemo.ipa`, and `SHA256SUMS.txt` from [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases).
- **Documentation**: Read [docs/v1.0.0-release-notes.md](docs/v1.0.0-release-notes.md) for the v1.0.0 GA summary, [docs/architecture.md](docs/architecture.md) for the 6-layer architecture, [docs/ui-design.md](docs/ui-design.md) for the Material 3 Expressive UI spec, and [docs/building.md](docs/building.md) to build from source.

## Acknowledgements

Inspired by [Wine](https://www.winehq.org/), [Darling](https://github.com/darlinghq/darling), [touchHLE](https://github.com/touchHLE/touchHLE), and [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf).
