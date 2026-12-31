<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  <strong>iOS Wine for ARM64 Android</strong> — a 100% native <strong>C++20 + ARM64 Assembly</strong> user-space compatibility layer that dismantles and rebuilds the iOS runtime stack to run decrypted ARM64 <code>.ipa</code> apps on Android without root or a VM.
</p>

<p align="center">
  <a href="#architecture">Architecture</a> ·
  <a href="docs/architecture.md">Design doc</a> ·
  <a href="docs/ui-design.md">Material 3 UI</a> ·
  <a href="docs/building.md">Building</a> ·
  <a href="README.zh.md">中文文档</a>
</p>

---

## Tech Stack (Zero-Java Core + Material 3 Expressive Shell)

- **Core iOS Wine Engine (`core/`, ~95%)**: Pure **C++20 + ARM64 Assembly + CMake** — zero Java/JVM dependency. Directly compatible with iOS C/ObjC/`libc++`/Swift ABIs and open-source native building blocks (`libdispatch`, Skia, FreeType+HarfBuzz, SPIRV-Cross/Vulkan).
- **Material 3 Expressive Android Shell (`android/`, ~5%)**: Latest **Material Design 3 (Material You Monet Dynamic Color, Edge-to-Edge, `LargeTopAppBar`, `ModalBottomSheet`, `ExtendedFloatingActionButton`)** built with Jetpack Compose + NDK JNI (`ASurfaceControl`/`AHardwareBuffer`/`AAudio`), calling `libbir_core` directly via CMake `externalNativeBuild` (see [docs/ui-design.md](docs/ui-design.md)).
- **Hybrid Clean-Room Strategy**: Clean-room shims out of the box (no Apple firmware required), plus an optional user-supplied `dyld_shared_cache` / IPSW base hook for complex commercial `.ipa` apps. Zero Apple proprietary assets in this repo.

## Architecture

| Subsystem | Directory | Responsibility |
|---|---|---|
| IPA / Binary Parsers | `core/ipa/` | `bplist00` & XML `Info.plist`, Apple `CgBI` PNG, ARM64/ARM64e Mach-O + FairPlay `cryptid`, `dyld_shared_cache` header |
| Mach-O / dyld Loader | `core/loader/` | ARM64 Mach-O 64-bit & Fat loader (4 KB / 16 KB pages), GOT / chained fixups, symbol router |
| Darwin / Mach Kernel | `core/kernel/` | `libSystem` BSD shims (`sysctlbyname`), Mach IPC (`mach_absolute_time`, `mach_port`), GCD (`libdispatch`) |
| Objective-C 2.0 | `core/objc/` | ARM64 assembly `objc_msgSend` (`objc_msg_arm64.S`) + Class/SEL/Method/ARC runtime |
| iOS Frameworks | `core/frameworks/` | Wine-style modular `Foundation`, `CoreGraphics`/`QuartzCore`, `UIKit`, `Metal → Vulkan` |
| Standalone CLI | `core/cli/` | Native `bir` executable for Linux ARM64 / Docker / Android testing |
| Android Host Shell | `android/` | Paper-thin APK shell + `ASurfaceControl` / `AAudio` JNI bridge |

## Acknowledgements

Inspired by [Wine](https://www.winehq.org/), [Darling](https://github.com/darlinghq/darling), [touchHLE](https://github.com/touchHLE/touchHLE), and [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf).
