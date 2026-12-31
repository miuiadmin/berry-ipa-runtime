<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  <strong>面向 ARM64 Android 的「iOS Wine」</strong>：100% 纯原生 <strong>C++20 + ARM64 汇编</strong> 用户态兼容层，无需 Root、不使用虚拟机，将 iOS 运行环境逐层拆解并补齐，让 Android 手机原生运行已脱壳的 ARM64 <code>.ipa</code> 应用。
</p>

<p align="center">
  <a href="#分层架构">分层架构</a> ·
  <a href="docs/architecture.md">架构设计</a> ·
  <a href="docs/ui-design.md">Material 3 界面规范</a> ·
  <a href="docs/building.md">编译指南</a> ·
  <a href="README.md">English</a>
</p>

---

## 技术栈定位（核心零 Java + 最新 Material 3 界面）

- **iOS Wine 核心引擎（`core/`，约 95% 代码）**：**纯 C++20 + ARM64 汇编 + CMake**，彻底不依赖 Java / JVM。与 iOS 底层 C / Objective-C / Swift / `libc++` ABI 零阻抗，可直接对接开源 C/C++ 基建（Apple 开源 `libdispatch`、Skia、FreeType+HarfBuzz、SPIRV-Cross/Vulkan）。
- **最新 Material Design 3 Android 壳（`android/`，约 5% 代码）**：基于 Jetpack Compose 采用最新 **Material 3 Expressive + Monet 动态取色（Material You）**、全面屏 Edge-to-Edge、`LargeTopAppBar`、`ModalBottomSheet` 与 `ExtendedFloatingActionButton`，通过 CMake `externalNativeBuild` 直接链接 `core/`，零 iOS 业务逻辑（详规见 [docs/ui-design.md](docs/ui-design.md)）。
- **混合洁净室策略**：默认纯洁净室运行（零 Apple 固件开箱可跑），同时预留用户自备 `dyld_shared_cache` / IPSW 底座通道。仓库不含任何 Apple 专有代码、固件或 `.ipa`。

## 分层架构

| 子系统 | 目录 | 核心职责 |
|---|---|---|
| IPA / 二进制解析 | `core/ipa/` | `bplist00` & XML `Info.plist`、Apple `CgBI` PNG、ARM64/ARM64e Mach-O 与 FairPlay `cryptid`、`dyld_shared_cache` 校验 |
| Mach-O / dyld 加载器 | `core/loader/` | ARM64 Mach-O 64-bit / Fat 装载（动态 4K/16K 页）、GOT / Chained Fixups 绑定、dyld 符号总路由 |
| Darwin / Mach 内核层 | `core/kernel/` | `libSystem` BSD 兼容（`sysctlbyname`）、Mach IPC（`mach_absolute_time`、`mach_port`）、GCD（`libdispatch`） |
| Objective-C 2.0 | `core/objc/` | ARM64 汇编 `objc_msgSend`（`objc_msg_arm64.S`）+ 类/SEL/ARC 运行时 |
| iOS 框架补全 | `core/frameworks/` | Wine 风格模块化：`Foundation`、`CoreGraphics`/`QuartzCore`、`UIKit`、`Metal → Vulkan` |
| 独立命令行 | `core/cli/` | 原生 `bir` CLI，可在 Linux ARM64 / Docker / Android 独立测试 |
| Android 极薄宿主壳 | `android/` | 最小 APK 壳 + `ASurfaceControl` / `AAudio` NDK JNI 桥 |

## 致谢

架构思路受 [Wine](https://www.winehq.org/)、[Darling](https://github.com/darlinghq/darling)、[touchHLE](https://github.com/touchHLE/touchHLE) 与 [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf) 启发。
