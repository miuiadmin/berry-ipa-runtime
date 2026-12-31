<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>iOS Wine for ARM64 Android (v0.2.0)</strong> — a 100% native <strong>C++20 + ARM64 Assembly</strong> user-space compatibility layer that dismantles and rebuilds the iOS runtime stack to run decrypted ARM64 <code>.ipa</code> apps on Android without root or a VM.
</p>

<p align="center">
  <a href="#v020-clean-room-stack--subsystem-coverage-matrix-m0m12">Coverage Matrix</a> ·
  <a href="docs/architecture.md">Architecture</a> ·
  <a href="docs/ui-design.md">Material 3 UI</a> ·
  <a href="docs/building.md">Building</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">Releases</a> ·
  <a href="README.zh.md">中文文档</a>
</p>

---

## Tech Stack (Zero-Java Core + Material 3 Expressive Shell)

- **Core iOS Wine Engine (`core/`, ~95%)**: Pure **C++20 + ARM64 Assembly + CMake** (`-fno-exceptions -fno-rtti`, 16 KB page-aligned) with zero Java/JVM dependency. Clean-room implementation from `.ipa` ingestion and modern Xcode Mach-O loading down to Darwin XNU translation, Objective-C 2.0 / Swift 5/6 runtimes, and modular iOS frameworks.
- **Material 3 Expressive Android Shell (`android/`, ~5%)**: Thin Jetpack Compose shell built with **Material Design 3 Expressive + Monet Dynamic Color (Material You)**, edge-to-edge layout, `LargeTopAppBar`, multi-space `FilterChip` switcher, 4-column squircle app grid, `ModalBottomSheet`, and `ExtendedFloatingActionButton`, linked directly to `libbir_core.a` via CMake `externalNativeBuild` (`ASurfaceControl` / `AHardwareBuffer` / `AAudio`). See [docs/ui-design.md](docs/ui-design.md).
- **Hybrid Clean-Room Strategy**: Runs decrypted `.ipa` apps out of the box with zero Apple proprietary assets in this repository, plus an optional user-supplied `dyld_shared_cache` indexer hook for complex commercial binaries.

## v0.2.0 Clean-Room Stack & Subsystem Coverage Matrix (M0–M12)

| Milestones | Subsystem | Directory | v0.2.0 Clean-Room Coverage |
|---|---|---|---|
| **M0** | Core Build & CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` static engine, standalone `bir` CLI, native & ARM64 Docker E2E test suites, 4 KB / 16 KB page support |
| **M1–M2** | IPA Pipeline & Containers | `core/ipa/` | Pure C++20 safe `ZipReader` (Zip-Slip & bounds checks), RFC 1951 raw `Inflate`, `bplist00` + XML `Info.plist`, full Apple `CgBI` (`BGRA → RGBA` + un-premultiply) PNG decoder, Mach-O / FairPlay `cryptid` inspector, `SpaceStore` multi-space sandbox installer |
| **M3–M4** | Modern Xcode Mach-O / dyld | `core/loader/` | 64-bit Mach-O & Fat Universal loader, `LC_DYLD_CHAINED_FIXUPS` (arm64 + arm64e PAC strip), `LC_DYLD_INFO_ONLY` binder, recursive `@rpath` dylib loader, `__mod_init_func` initializers, symbol router, optional `dyld_shared_cache` indexer |
| **M5** | Darwin XNU Kernel & GCD | `core/kernel/` | ARM64 `svc #0x80` syscall dispatcher, sandbox path remapping, `O_*` / `MAP_*` / `errno` translation, `libSystem` BSD shims, Mach IPC (`mach_absolute_time`, ports, semaphores), GCD (`libdispatch`) with Apple Blocks |
| **M6–M7** | Language Runtimes | `core/objc/`, `core/swift/` | ARM64 ASM `_objc_msgSend` & `_objc_msgSendSuper2` (`objc_msg_arm64.S`), Mach-O `__objc_*` section loader, Class/SEL/ARC, Apple Blocks ABI (`_Block_copy`/`_Block_release`), Swift 5/6 ARM64 runtime shim (`libswiftCore` ARC, `swift_once`, Error/ObjC bridge) |
| **M8** | CoreFoundation & Foundation | `core/frameworks/` | Toll-free CoreFoundation (`CFString`/`CFArray`/`CFDictionary`/`CFData`/`CFNumber`); Foundation (`NSJSONSerialization`, sandbox `NSFileManager`, persistent `NSUserDefaults`, `NSRunLoop`/`NSTimer`, live POSIX HTTP/1.1 `NSURLSession` with Block callbacks) |
| **M9** | CoreGraphics / QuartzCore & UIKit | `core/frameworks/` | `CGContext` 2D rasterizer (Porter-Duff `SrcOver`, rounded rects, `5×7` bitmap font), `CALayer` / `CADisplayLink` / `CABasicAnimation`; `UIWindow`, `UIViewController`, `UINavigationController`, `UILabel`, `UIButton`, `UIImageView`, `UITextField`, `UISwitch`, `UIAlertController` |
| **M10** | Metal → Vulkan & CoreAudio → AAudio | `core/frameworks/` | Runtime `libvulkan.so` GPU probe (Adreno / Mali / Lavapipe physical device discovery + software fallback) & `MTLTexture` rasterizer; `CoreAudio` / `AudioUnit` 48 kHz stereo PCM callback bridge to Android `AAudio` |
| **M11** | Security, Crypto & System Services | `core/frameworks/` | Persistent container Keychain shim + pure C++20 `CC_SHA256` / `CC_MD5`; `UIDevice`, `NSLocale`, `CoreLocation`, `UserNotifications`, `AVAudioSession` |
| **M12** | Android Host Shell | `android/` | Thin Material Design 3 Expressive + Monet Dynamic Color APK shell with `ASurfaceControl` / `AHardwareBuffer` / `AAudio` JNI bridge ([docs/ui-design.md](docs/ui-design.md)) |

## Downloads & Docs

- **Prebuilt Releases**: Grab the Material 3 Android APK, sample `BerryUIKitDemo.ipa`, and `SHA256SUMS.txt` from [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases).
- **Deep Dive**: Read [docs/architecture.md](docs/architecture.md) for the full 6-layer design, [docs/ui-design.md](docs/ui-design.md) for the Material 3 Expressive UI spec, and [docs/building.md](docs/building.md) to build from source.

## Acknowledgements

Inspired by [Wine](https://www.winehq.org/), [Darling](https://github.com/darlinghq/darling), [touchHLE](https://github.com/touchHLE/touchHLE), and [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf).
