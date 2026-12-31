<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>面向 ARM64 Android 的「iOS Wine」（v0.2.0）</strong>：100% 纯原生 <strong>C++20 + ARM64 汇编</strong> 用户态兼容层，无需 Root、不使用虚拟机，将 iOS 运行环境逐层拆解并洁净室补齐，让 Android 手机原生运行已脱壳的 ARM64 <code>.ipa</code> 应用。
</p>

<p align="center">
  <a href="#v020-洁净室架构与子系统覆盖矩阵m0m12">覆盖矩阵</a> ·
  <a href="docs/architecture.md">架构设计</a> ·
  <a href="docs/ui-design.md">Material 3 界面规范</a> ·
  <a href="docs/building.md">编译指南</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">发布下载</a> ·
  <a href="README.md">English</a>
</p>

---

## 技术栈定位（零 Java 核心 + Material 3 Expressive 极薄壳）

- **iOS Wine 核心引擎（`core/`，约 95% 代码）**：纯 **C++20 + ARM64 汇编 + CMake**（`-fno-exceptions -fno-rtti`，全面适配 Android 16 KB 页），彻底零 Java/JVM 依赖。从 `.ipa` 解包与现代 Xcode Mach-O 加载，到 Darwin XNU 翻译、Objective-C 2.0 / Swift 5/6 运行时及核心框架均由原生洁净室实现。
- **Material 3 Expressive Android 壳（`android/`，约 5% 代码）**：基于 Jetpack Compose 打造的 **Material Design 3 Expressive + Monet 动态取色（Material You）**极薄壳，具备全面屏 Edge-to-Edge、`LargeTopAppBar`、多空间 `FilterChip` 切换、4 列圆角图标网格、`ModalBottomSheet` 与 `ExtendedFloatingActionButton`，经 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a`（`ASurfaceControl` / `AHardwareBuffer` / `AAudio`），Kotlin 层零 iOS 解析逻辑（详规见 [docs/ui-design.md](docs/ui-design.md)）。
- **混合洁净室策略**：仓库不含任何 Apple 专有代码、固件或 `.ipa`，默认洁净室开箱即跑，并预留可选用户自备 `dyld_shared_cache` 索引挂载通道以增强复杂商业应用兼容度。

## v0.2.0 洁净室架构与子系统覆盖矩阵（M0–M12）

| 里程碑 | 子系统 | 目录 | v0.2.0 洁净室能力覆盖 |
|---|---|---|---|
| **M0** | 核心构建与 CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` 静态核心、独立 `bir` CLI、宿主与 ARM64 Docker 端到端测试、4 KB / 16 KB 页对齐 |
| **M1–M2** | IPA 解析与空间容器 | `core/ipa/` | 纯 C++20 安全 `ZipReader`（路径穿越与越界防护）、RFC 1951 裸 `Inflate`、`bplist00` + XML `Info.plist`、完整 Apple `CgBI`（`BGRA → RGBA` + 去预乘）PNG 解码、Mach-O / FairPlay `cryptid` 校验、`SpaceStore` 多空间沙箱安装器 |
| **M3–M4** | Modern Xcode Mach-O / dyld | `core/loader/` | 64-bit Mach-O / Fat Universal 加载器、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离）、`LC_DYLD_INFO_ONLY` 绑定、递归 `@rpath` dylib 加载、`__mod_init_func` 构造器执行、符号总路由、可选 `dyld_shared_cache` 索引器 |
| **M5** | Darwin XNU 内核与 GCD | `core/kernel/` | ARM64 `svc #0x80` 系统调用分发、沙箱路径重映射、`O_*` / `MAP_*` / `errno` 翻译、`libSystem` BSD 垫片、Mach IPC（`mach_absolute_time`/Port/Semaphore）、支持 Apple Blocks 的 GCD（`libdispatch`） |
| **M6–M7** | 语言运行时 | `core/objc/`, `core/swift/` | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`（`objc_msg_arm64.S`）、Mach-O `__objc_*` 段加载、Class/SEL/ARC、Apple Blocks ABI（`_Block_copy`/`_Block_release`）、Swift 5/6 ARM64 运行时垫片（`libswiftCore` ARC、`swift_once`、Error/ObjC 桥接） |
| **M8** | CoreFoundation & Foundation | `core/frameworks/` | Toll-free 桥接 CoreFoundation（`CFString`/`CFArray`/`CFDictionary`/`CFData`/`CFNumber`）；Foundation（`NSJSONSerialization`、沙箱 `NSFileManager`、持久化 `NSUserDefaults`、`NSRunLoop`/`NSTimer`、真 POSIX HTTP/1.1 `NSURLSession` 及 Block 回调） |
| **M9** | CoreGraphics / QuartzCore & UIKit | `core/frameworks/` | `CGContext` 2D 光栅化（Porter-Duff `SrcOver`、圆角裁剪、内建 `5×7` 字体）、`CALayer` / `CADisplayLink` / `CABasicAnimation`；`UIWindow`、`UIViewController`、`UINavigationController`、`UILabel`、`UIButton`、`UIImageView`、`UITextField`、`UISwitch`、`UIAlertController` |
| **M10** | Metal → Vulkan & CoreAudio → AAudio | `core/frameworks/` | 运行时 `libvulkan.so` GPU 探测（Adreno / Mali / Lavapipe 物理设备识别 + 软渲染回落）与 `MTLTexture` 光栅化器；`CoreAudio` / `AudioUnit` 48 kHz 立体声 PCM 回调桥接 Android `AAudio` |
| **M11** | Security、加密与系统服务 | `core/frameworks/` | 容器持久化 Keychain 垫片 + 纯 C++20 `CC_SHA256` / `CC_MD5`；`UIDevice`、`NSLocale`、`CoreLocation`、`UserNotifications`、`AVAudioSession` |
| **M12** | Android 极薄宿主壳 | `android/` | Material Design 3 Expressive + Monet 动态取色 APK 壳 + `ASurfaceControl` / `AHardwareBuffer` / `AAudio` NDK JNI 桥（详见 [docs/ui-design.md](docs/ui-design.md)） |

## 下载与文档

- **预编译发布包**：前往 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases) 获取 Material 3 Android APK、示例 `BerryUIKitDemo.ipa` 与 `SHA256SUMS.txt`。
- **延伸阅读**：完整六层技术设计见 [docs/architecture.md](docs/architecture.md)，界面规范见 [docs/ui-design.md](docs/ui-design.md)，源码编译见 [docs/building.md](docs/building.md)。

## 致谢

架构思路受 [Wine](https://www.winehq.org/)、[Darling](https://github.com/darlinghq/darling)、[touchHLE](https://github.com/touchHLE/touchHLE) 与 [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf) 启发。
