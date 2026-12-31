<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>面向 ARM64 Android 的「iOS Wine」（v0.6.0）</strong>：100% 纯原生 <strong>C++20 + ARM64 汇编</strong> 用户态兼容层，无需 Root、不使用虚拟机，将 iOS 运行环境逐层拆解并洁净室补齐，让 Android 手机原生运行已脱壳的 ARM64 <code>.ipa</code> 应用。
</p>

<p align="center">
  <a href="#ci-与真实-arm64-mach-o-端到端验证">CI 与 E2E</a> ·
  <a href="#v060-洁净室架构与子系统覆盖矩阵m0m18">覆盖矩阵</a> ·
  <a href="docs/architecture.md">架构设计</a> ·
  <a href="docs/ui-design.md">Material 3 界面规范</a> ·
  <a href="docs/building.md">编译指南</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">发布下载</a> ·
  <a href="README.md">English</a>
</p>

---

## 技术栈定位（零 Java 核心 + Material 3 Expressive 极薄壳）

- **iOS Wine 核心引擎（`core/`，约 95% 代码）**：纯 **C++20 + ARM64 汇编 + CMake**（`-fno-exceptions -fno-rtti`，全面适配 Android 4 KB / 16 KB 页），彻底零 Java/JVM 依赖。内置类 Wine 原生 CLI（`bir info|install|run <app.ipa|bin.macho>`）、`BIR_STUB_MISSING` 中继桩、Darwin ARM64 `svc #0x80` Carry-flag 陷阱、Objective-C 2.0 / Swift 5/6 运行时及核心框架与系统库垫片。
- **Material 3 Expressive Android 壳（`android/`，约 5% 代码）**：基于 Jetpack Compose 打造的 **Material Design 3 Expressive + Monet 动态取色**极薄壳，支持全面屏 Edge-to-Edge、多空间 `FilterChip`、4 列圆角应用网格及 **`RuntimeDiagnosticsSheet`**（核心版本、Vulkan GPU 探测、`BIR_STUB_MISSING` 开关与可选 `dyld_shared_cache` 底座导入），经 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a`（`ASurfaceControl` / `AHardwareBuffer` / `AAudio`），Kotlin 层零 iOS 解析逻辑（详规见 [docs/ui-design.md](docs/ui-design.md)）。
- **混合洁净室策略**：仓库不含任何 Apple 专有代码、固件或 `.ipa`，默认洁净室开箱即跑，并预留可选用户自备 `dyld_shared_cache` 索引挂载通道以增强复杂商业应用兼容度。

## CI 与真实 ARM64 Mach-O 端到端验证

每次提交均执行 **58 项 C++20 单元测试**（`bir_unit_tests`，覆盖 x86_64 与 ARM64），并在原生 ARM64 Docker 非特权 `nobody` 下完成 **3 项真实 ARM64 Mach-O 端到端测试**（`tests/run-arm64-docker.sh`）：

1. **Console `NSLog` 执行测试（`tests/gen_macho_test.py`）**：加载真实 64-bit ARM64 Mach-O，通过 `bir` 验证 ARM64 `_objc_msgSend`、`NSString` 与 `NSLog` 输出。
2. **2-Frame 交互式 `UIButton` 触摸 + `CgBI` 渲染闭环（`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`）**：打包真实 `BerryUIKitDemo.ipa`，解码 Apple `CgBI` PNG、光栅化第 1 帧、注入合成触摸触发 `UIButton` 回调并校验第 2 帧宿主像素。
3. **Modern Xcode 15/16 Mach-O 全链路测试（`tests/gen_xcode_objc_macho.py`）**：实测 `LC_DYLD_CHAINED_FIXUPS`、`__mod_init_func` 静态构造、`__objc_classlist` small relative `method_t`、`__cfstring` 常量字面量与 `_objc_msgSendSuper2` 父类派发。

## v0.6.0 洁净室架构与子系统覆盖矩阵（M0–M18）

| 里程碑 | 子系统 | 目录 | v0.6.0 洁净室能力覆盖 |
|---|---|---|---|
| **M0, M17** | 核心构建与 Wine 风格 `bir` CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` 静态核心、16 KB 页对齐、Wine 风格 `bir info` / `bir install` / `bir run <path.ipa\|path.macho>`、58 项 C++20 单元测试 + 3 项真实 ARM64 Mach-O CI E2E |
| **M1–M2** | IPA 解析与空间容器 | `core/ipa/` | 纯 C++20 安全 `ZipReader`（路径穿越与越界防护）、RFC 1951 裸 `Inflate`、`bplist00` + XML `Info.plist`、Apple `CgBI`（`BGRA → RGBA` + 去预乘）PNG 解码、Mach-O / FairPlay `cryptid` 校验、`SpaceStore` 多空间沙箱 |
| **M3–M4, M15–M16** | Modern Xcode Mach-O / `libdyld` | `core/loader/` | 64-bit Mach-O / Fat Universal 加载器、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离）、`LC_DYLD_INFO_ONLY`、递归 `@rpath` dylib、`__mod_init_func`、`libdyld` + Wine 中继桩（`BIR_STUB_MISSING`）、可选 `dyld_shared_cache` 索引器 |
| **M5, M13, M15** | Darwin XNU 内核、`libSystem` 与 GCD | `core/kernel/` | ARM64 `svc #0x80` 系统调用分发 + Carry-flag 信号陷阱、沙箱路径重映射、`O_*`/`MAP_*`/`errno` ABI 翻译、Darwin `libSystem` ABI（`___error`、`___*_chk`、`os_unfair_lock`）、Mach IPC、支持 Apple Blocks 的 GCD |
| **M6–M7, M14, M17–M18** | 语言运行时与底层系统库 | `core/objc/`, `core/swift/`, `core/kernel/` | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`、`__objc_*`（small relative `method_t` 与 `__cfstring`）、`libobjc` Associated Objects / Method Swizzling / ARC Weak Table、Apple Blocks ABI、Swift 5/6 + Concurrency ABI、`libc++abi` / `libiconv` / `libxml2` 垫片 |
| **M8, M13–M14, M16** | CoreFoundation、Foundation 与存储 | `core/frameworks/` | Toll-free CoreFoundation；Foundation `%@` 格式化、KVC/KVO、`NSRegularExpression`、`NSPropertyListSerialization`、`NSJSONSerialization`、沙箱 `NSFileManager`、持久化 `NSUserDefaults`、`NSRunLoop`/`NSTimer`、HTTPS/TLS + Chunked HTTP `NSURLSession`/`NSMutableURLRequest`、`libsqlite3` 混合引擎 |
| **M9, M14–M17** | CoreGraphics、CoreText、CoreImage 与 UIKit | `core/frameworks/` | `CGContext` 2D 光栅化 + Paths / Gradients / `CGAffineTransform`、`CoreText`/FreeType 排版、`CoreImage` 滤镜、60Hz CoreAnimation 补间（`CALayer`/`CADisplayLink`/`CABasicAnimation`）、`UIWindow`/`UIViewController`/`UINavigationController`/`UITableView`/`UIScrollView`/手势/`WKWebView`/`UIButton`/`UILabel`/`UIImageView`/`UITextField`/`UISwitch`/`UIAlertController` |
| **M10, M13, M15, M17–M18** | Metal → Vulkan、OpenGL ES 与音视频 | `core/frameworks/` | Metal → Vulkan（`libvulkan.so` GPU 探测、`VkRenderPass`、`MTLLibrary`、`MTLRenderPipelineState` + 软渲染回落）、OpenGL ES / `EAGLContext`、`AVPlayer` / CoreMedia、`CoreAudio` / `AudioUnit` → Android `AAudio` |
| **M11, M16** | Security、加密、压缩与系统服务 | `core/frameworks/` | 容器持久化 Keychain、纯 C++20 FIPS-197 AES-128 / HMAC-SHA256 / `CC_SHA256` / `CC_MD5` / `libz`；`UIDevice`/`NSLocale`/`CoreLocation`/`UserNotifications`/`AVAudioSession` |
| **M12, M16** | Android 极薄宿主壳 | `android/` | Material Design 3 Expressive + Monet 动态取色 APK 壳 + `RuntimeDiagnosticsSheet` + `ASurfaceControl` / `AHardwareBuffer` / `AAudio` JNI 桥（详见 [docs/ui-design.md](docs/ui-design.md)） |

## 快速体验与下载

```bash
bir info BerryUIKitDemo.ipa
bir install BerryUIKitDemo.ipa --space default
bir run BerryUIKitDemo.ipa
```

- **预编译发布包**：前往 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases) 获取 Material 3 Android APK、示例 `BerryUIKitDemo.ipa` 与 `SHA256SUMS.txt`。
- **延伸阅读**：完整六层技术设计见 [docs/architecture.md](docs/architecture.md)，界面规范见 [docs/ui-design.md](docs/ui-design.md)，源码编译见 [docs/building.md](docs/building.md)。

## 致谢

架构思路受 [Wine](https://www.winehq.org/)、[Darling](https://github.com/darlinghq/darling)、[touchHLE](https://github.com/touchHLE/touchHLE) 与 [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf) 启发。
