<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  A rootless virtual space APK for arm64 Android phones that unpacks, loads, and runs decrypted ARM64 iOS <code>.ipa</code> apps natively — by dismantling and rebuilding the iOS user-space runtime layer by layer.
</p>

<p align="center">
  <a href="#getting-started">Getting started</a> ·
  <a href="#architecture">Architecture</a> ·
  <a href="docs/architecture.md">Design doc</a> ·
  <a href="docs/building.md">Building</a> ·
  <a href="README.zh.md">中文文档</a>
</p>

---

## Why Berry IPA Runtime?

iOS is closed-source, so instead of relying on heavyweight emulation or a full VM, **Berry IPA Runtime** takes the **hybrid clean-room dismantling approach**:

1. **Native ARM64 execution**: Modern Android phones and iPhones share the exact same ARM64 ISA — no CPU emulation needed.
2. **Clean-room runtime by default**: Built-in ARM64 Mach-O/dyld loader, Darwin BSD + Mach IPC translation layer, ARM64 `objc_msgSend` Objective-C 2.0 runtime, and modular `CoreFoundation` / `Foundation` / `CoreGraphics` / `QuartzCore` / `UIKit` / `Metal → Vulkan` / `CoreAudio → AAudio` shims — zero Apple firmware required out of the box.
3. **Optional iOS Runtime Base channel**: For complex commercial `.ipa` apps, users can optionally import a self-supplied decrypted iOS IPSW / `dyld_shared_cache` into a virtual space. This repository contains **zero** Apple proprietary code, binaries, or firmware.

## Architecture

| Layer | Directory | Responsibility |
|---|---|---|
| Virtual Space APK | `app/` | Material 3 Compose desktop, multi-space cloning, `.ipa` import, fullscreen `AppSessionActivity` |
| Pure Kotlin Core | `shared/` | Safe ZIP, Binary (`bplist00`) & XML `Info.plist`, Apple `CgBI` PNG → RGBA converter, Mach-O 64/Fat + FairPlay `cryptid` inspector, iOS sandbox container store, IPSW/`dyld_shared_cache` importer |
| ARM64 Runtime | `runtime/` | `bir` (`libbir_exec.so`): Mach-O 64-bit loader (4 KB/16 KB pages), dyld bind resolver, Darwin/Mach syscalls, ARM64 `objc_msgSend` + ObjC 2.0 + Foundation + UIKit/CG clean-room shims |
| Display/Audio ABI | `protocol/` | Single ABI header `disp.h` shared by `bir` and Android JNI |
| Android NDK Bridge | `native/` | `libbir_native.so`: 12-layer atomic `ASurfaceControl` + `AHardwareBuffer`, `AAudio` ring, non-blocking touch/gesture input pipes |

## Getting Started

```bash
# 1. Run pure-Kotlin unit tests (bplist00, CgBI PNG, Mach-O, IPA, SpaceStore)
./gradlew :shared:test

# 2. Run real ARM64 Mach-O execution test in arm64 Docker (unprivileged nobody)
bash tests/run-m1-docker.sh

# 3. Build full runtime + NDK JNI + Android arm64 Debug APK
bash build.sh
# Output: build/berry-ipa-runtime-debug.apk
```

See [docs/building.md](docs/building.md) and [docs/architecture.md](docs/architecture.md) for details.

## Acknowledgements

Inspired by open-source Darwin/iOS compatibility research including [Darling](https://github.com/darlinghq/darling), [touchHLE](https://github.com/touchHLE/touchHLE), and [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf), and built in the sibling virtual-space architecture of [berry-hap-runtime](https://github.com/miuiadmin/berry-hap-runtime).
