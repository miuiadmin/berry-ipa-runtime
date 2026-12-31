<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>iOS Wine for ARM64 Android (v0.6.0)</strong> — a 100% native <strong>C++20 + ARM64 Assembly</strong> user-space compatibility layer that dismantles and rebuilds the iOS runtime stack to run decrypted ARM64 <code>.ipa</code> apps on Android without root or a VM.
</p>

<p align="center">
  <a href="#verified-ci--real-arm64-mach-o-e2e-suite">CI &amp; E2E</a> ·
  <a href="#v060-clean-room-stack--subsystem-coverage-matrix-m0m18">Coverage Matrix</a> ·
  <a href="docs/architecture.md">Architecture</a> ·
  <a href="docs/ui-design.md">Material 3 UI</a> ·
  <a href="docs/building.md">Building</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">Releases</a> ·
  <a href="README.zh.md">中文文档</a>
</p>

---

## Tech Stack (Zero-Java Core + Material 3 Expressive Shell)

- **Core iOS Wine Engine (`core/`, ~95%)**: Pure **C++20 + ARM64 Assembly + CMake** (`-fno-exceptions -fno-rtti`, 4 KB / 16 KB page-aligned) with zero Java/JVM dependency. Includes a standalone Wine-like `bir` CLI (`bir info|install|run <app.ipa|bin.macho>`), `BIR_STUB_MISSING` Wine relay stubs, Darwin ARM64 `svc #0x80` Carry-flag trapping, Objective-C 2.0 / Swift 5/6 runtimes, and modular iOS framework & system-library shims.
- **Material 3 Expressive Android Shell (`android/`, ~5%)**: Thin Jetpack Compose shell built with **Material Design 3 Expressive + Monet Dynamic Color**, edge-to-edge layout, multi-space `FilterChip` switcher, 4-column squircle app grid, **`RuntimeDiagnosticsSheet`** (live core/GPU telemetry, `BIR_STUB_MISSING` relay toggle, optional `dyld_shared_cache` import), and direct NDK linking to `libbir_core.a` (`ASurfaceControl` / `AHardwareBuffer` / `AAudio`). See [docs/ui-design.md](docs/ui-design.md).
- **Hybrid Clean-Room Strategy**: Runs decrypted `.ipa` apps out of the box with zero Apple proprietary assets in this repository, plus an optional user-supplied `dyld_shared_cache` indexer hook for complex commercial binaries.

## Verified CI & Real ARM64 Mach-O E2E Suite

Every commit runs **58 C++20 unit tests** (`bir_unit_tests` on x86_64 & ARM64) plus **3 real ARM64 Mach-O end-to-end tests** executed under unprivileged `nobody` in native ARM64 Docker (`tests/run-arm64-docker.sh`):

1. **Console `NSLog` Execution (`tests/gen_macho_test.py`)**: Boots a real 64-bit ARM64 Mach-O binary via `bir`, exercising ARM64 `_objc_msgSend`, `NSString`, and `NSLog`.
2. **2-Frame Interactive `UIButton` Touch + `CgBI` Pipeline (`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`)**: Packages `BerryUIKitDemo.ipa`, decodes Apple `CgBI` PNG assets, renders Frame 1, injects a synthetic `UIButton` touch callback, and verifies Frame 2 host pixels.
3. **Modern Xcode 15/16 Mach-O Full Stack (`tests/gen_xcode_objc_macho.py`)**: Executes a real ARM64 Mach-O using `LC_DYLD_CHAINED_FIXUPS`, `__mod_init_func` initializers, `__objc_classlist` small relative `method_t`, `__cfstring` literals, and `_objc_msgSendSuper2`.

## v0.6.0 Clean-Room Stack & Subsystem Coverage Matrix (M0–M18)

| Milestones | Subsystem | Directory | v0.6.0 Clean-Room Coverage |
|---|---|---|---|
| **M0, M17** | Core Build & Wine-like `bir` CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` static engine, 16 KB page support, Wine-like `bir info` / `bir install` / `bir run <path.ipa\|path.macho>`, 58 C++20 unit tests + 3 real ARM64 Mach-O CI E2E suites |
| **M1–M2** | IPA Pipeline & Containers | `core/ipa/` | Pure C++20 safe `ZipReader` (Zip-Slip & bounds checks), RFC 1951 raw `Inflate`, `bplist00` + XML `Info.plist`, Apple `CgBI` (`BGRA → RGBA` + un-premultiply) PNG decoder, Mach-O / FairPlay `cryptid` inspector, `SpaceStore` multi-space sandbox |
| **M3–M4, M15–M16** | Modern Xcode Mach-O / `libdyld` | `core/loader/` | 64-bit Mach-O & Fat Universal loader, `LC_DYLD_CHAINED_FIXUPS` (arm64 + arm64e PAC strip), `LC_DYLD_INFO_ONLY`, recursive `@rpath` dylib loader, `__mod_init_func`, `libdyld` + Wine relay stubs (`BIR_STUB_MISSING`), optional `dyld_shared_cache` indexer |
| **M5, M13, M15** | Darwin XNU Kernel, `libSystem` & GCD | `core/kernel/` | ARM64 `svc #0x80` syscall dispatcher + Carry-flag signal trap, sandbox path remapping, `O_*`/`MAP_*`/`errno` ABI translation, Darwin `libSystem` ABI (`___error`, `___*_chk`, `os_unfair_lock`), Mach IPC, GCD (`libdispatch`) with Apple Blocks |
| **M6–M7, M14, M17–M18** | Language Runtimes & System Libs | `core/objc/`, `core/swift/`, `core/kernel/` | ARM64 ASM `_objc_msgSend` / `_objc_msgSendSuper2`, `__objc_*` (small relative `method_t` & `__cfstring`), `libobjc` Associated Objects / Method Swizzling / ARC Weak Table, Apple Blocks ABI, Swift 5/6 + Concurrency ABI, `libc++abi` / `libiconv` / `libxml2` shims |
| **M8, M13–M14, M16** | CoreFoundation, Foundation & Storage | `core/frameworks/` | Toll-free CoreFoundation; Foundation `%@` formatting, KVC/KVO, `NSRegularExpression`, `NSPropertyListSerialization`, `NSJSONSerialization`, sandbox `NSFileManager`, persistent `NSUserDefaults`, `NSRunLoop`/`NSTimer`, HTTPS/TLS + chunked HTTP `NSURLSession`/`NSMutableURLRequest`, `libsqlite3` hybrid engine |
| **M9, M14–M17** | CoreGraphics, CoreText, CoreImage & UIKit | `core/frameworks/` | `CGContext` 2D rasterizer + Paths / Gradients / `CGAffineTransform`, `CoreText`/FreeType typography, `CoreImage` filters, 60Hz CoreAnimation tweens (`CALayer`/`CADisplayLink`/`CABasicAnimation`), `UIWindow`, `UIViewController`, `UINavigationController`, `UITableView`, `UIScrollView`/Gestures, `WKWebView`, `UIButton`/`UILabel`/`UIImageView`/`UITextField`/`UISwitch`/`UIAlertController` |
| **M10, M13, M15, M17–M18** | Metal → Vulkan, OpenGL ES & Media/Audio | `core/frameworks/` | Metal → Vulkan (`libvulkan.so` GPU probe, `VkRenderPass`, `MTLLibrary`, `MTLRenderPipelineState` + software fallback), OpenGL ES / `EAGLContext`, `AVPlayer` / CoreMedia, `CoreAudio` / `AudioUnit` → Android `AAudio` |
| **M11, M16** | Security, Crypto, Compression & Services | `core/frameworks/` | Persistent container Keychain, pure C++20 FIPS-197 AES-128 / HMAC-SHA256 / `CC_SHA256` / `CC_MD5` / `libz`; `UIDevice`, `NSLocale`, `CoreLocation`, `UserNotifications`, `AVAudioSession` |
| **M12, M16** | Android Host Shell | `android/` | Thin Material Design 3 Expressive + Monet Dynamic Color APK shell with `RuntimeDiagnosticsSheet` and `ASurfaceControl` / `AHardwareBuffer` / `AAudio` JNI bridge ([docs/ui-design.md](docs/ui-design.md)) |

## Quick CLI & Downloads

```bash
bir info BerryUIKitDemo.ipa
bir install BerryUIKitDemo.ipa --space default
bir run BerryUIKitDemo.ipa
```

- **Prebuilt Releases**: Grab the Material 3 Android APK, sample `BerryUIKitDemo.ipa`, and `SHA256SUMS.txt` from [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases).
- **Deep Dive**: Read [docs/architecture.md](docs/architecture.md) for the full 6-layer design, [docs/ui-design.md](docs/ui-design.md) for the Material 3 Expressive UI spec, and [docs/building.md](docs/building.md) to build from source.

## Acknowledgements

Inspired by [Wine](https://www.winehq.org/), [Darling](https://github.com/darlinghq/darling), [touchHLE](https://github.com/touchHLE/touchHLE), and [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf).
