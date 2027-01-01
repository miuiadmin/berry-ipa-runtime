<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases"><img src="https://img.shields.io/github/v/release/miuiadmin/berry-ipa-runtime?label=release" alt="Releases"></a>
</p>

<p align="center">
  <strong>面向 ARM64 Android 的「iOS Wine」（v1.0.0 GA）</strong>：100% 纯原生 <strong>C++20 + ARM64 汇编</strong> 用户态兼容层（<code>core/</code> 彻底零 Java/JVM），无需 Root、不使用虚拟机、无需 Apple 固件，让 Android 手机原生运行已脱壳的 ARM64 <code>.ipa</code> 应用。
</p>

<p align="center">
  <a href="docs/v1.0.0-release-notes.md">v1.0.0 发布说明</a> ·
  <a href="#ci-与全部-6-项原生-arm64-门禁验证">CI 与 6 项门禁</a> ·
  <a href="#v100-ga-洁净室架构与子系统覆盖矩阵m0m21">覆盖矩阵</a> ·
  <a href="docs/architecture.md">架构设计</a> ·
  <a href="docs/ui-design.md">Material 3 界面规范</a> ·
  <a href="docs/building.md">编译指南</a> ·
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/releases">发布下载</a> ·
  <a href="README.md">English</a>
</p>

---

## 技术栈定位（零 Java 核心 + Material 3 Expressive 极薄壳）

- **100% 纯原生 C++20 + ARM64 汇编核心（`core/`，约 95% 代码）**：编译为静态引擎 `libbir_core.a`（`-fno-exceptions -fno-rtti`，全面适配 Android 4 KB / 16 KB 内存页），**`core/` 零 Java/JVM 依赖**。内置类 Wine 原生 CLI（`bir info|install|run <app.ipa|bin.macho>`）、`BIR_STUB_MISSING` 中继桩、Darwin ARM64 `svc #0x80` Carry-flag 陷阱、Objective-C 2.0 / Swift 5/6 运行时、实时 Metal → Vulkan 1.3 SPIR-V GPU 渲染管线及全栈 iOS 框架垫片。
- **Material Design 3 Expressive + Monet 动态取色极薄 Android ARM64 壳（`android/`，约 5% 代码）**：基于 Jetpack Compose 打造，支持 **Monet 动态取色**、全面屏 Edge-to-Edge、多空间 `FilterChip`、4 列圆角应用网格与 **`RuntimeDiagnosticsSheet`**（核心版本、Vulkan GPU 探测、`BIR_STUB_MISSING` 开关及可选 `dyld_shared_cache` 底座导入），经 CMake `externalNativeBuild` 直接静态链接 `libbir_core.a` 并透传 `ASurfaceControl` / `AHardwareBuffer` / `AAudio` / Android `SensorBridge`，Kotlin 层零 iOS 解析逻辑（详规见 [docs/ui-design.md](docs/ui-design.md)）。
- **零 Apple 固件洁净室 + 可选 `dyld_shared_cache` 混合架构**：仓库不含任何 Apple 固件、专有代码或 `.ipa`，默认洁净室开箱即跑，并预留可选用户自备 `dyld_shared_cache` 索引挂载接口以增强复杂商业应用兼容度。

## CI 与全部 6 项原生 ARM64 门禁验证

- **99/99 项 C++20 单元测试（`bir_unit_tests`, v0.1.0000-beta）**在 **`-Wall -Wextra -Werror`** 下跨 **x86_64 Linux**、**ARM64 Linux** 与 **Android NDK 28.2 `aarch64`** 全量通过。
- **全部 6 项原生 ARM64 CI 门禁**在原生 ARM64 Docker 非特权 `nobody` 下端到端执行（`tests/run-arm64-docker.sh`）：
  1. **Console Mach-O（`tests/gen_macho_test.py`）**：加载真实 64-bit ARM64 Mach-O，经 `bir` 验证 ARM64 `_objc_msgSend`、`NSString` 与 `NSLog` 输出。
  2. **2-Frame 交互式 `UIButton` 触摸 + `CgBI`（`tools/build-demo-ipa.py` + `tests/test_uikit_host_loopback.cc`）**：打包真实 `BerryUIKitDemo.ipa`，解码 Apple `CgBI` PNG、光栅化第 1 帧、注入合成触摸触发 `UIButton` 回调并校验第 2 帧宿主像素。
  3. **Modern Xcode ChainedFixups + ObjC + Super2（`tests/gen_xcode_objc_macho.py`）**：实测 `LC_DYLD_CHAINED_FIXUPS`、`__mod_init_func`、`__objc_classlist` small relative `method_t`、`__cfstring` 与 `_objc_msgSendSuper2`。
  4. **真实 Swift 5/6 Mach-O（`tests/gen_swift_macho.py`）**：执行真实 ARM64 Swift 5/6 PIE Mach-O，验证 `LC_DYLD_CHAINED_FIXUPS`、`swift_once`、ARC 与 Swift `String` → `NSString` → `NSLog`。
  5. **多动态库 `@rpath` Mach-O（`tests/gen_dylib_e2e.py`）**：加载真实 ARM64 客户端与嵌入 `@rpath` 动态库，验证跨镜像 `LC_DYLD_CHAINED_FIXUPS` 符号绑定。
  6. **真实 Metal → Vulkan 1.3 SPIR-V Lavapipe GPU 管线**：在 Vulkan 1.3（Mesa Lavapipe ICD）上端到端驱动 Metal 命令编码与内嵌 SPIR-V 着色器，验证 `VkDevice`、`VkShaderModule`、`VkPipeline`、离屏 `VkRenderPass` 及 Staging Buffer 回读像素。

## v1.0.0 GA 洁净室架构与子系统覆盖矩阵（M0–M21+）

| 里程碑 | 子系统 | 目录 | v1.0.0 GA 洁净室能力覆盖 |
|---|---|---|---|
| **M0, M17** | 核心构建与类 Wine `bir` CLI | `core/cli/`, `CMakeLists.txt` | `libbir_core.a` 静态核心、`-Wall -Wextra -Werror`（x86_64 / ARM64 Linux / Android NDK 28.2 aarch64）、16 KB 页对齐、`bir info` / `install` / `run <path.ipa\|path.macho>`、99/99 单元测试 + 7 项 ARM64 CI 门禁 |
| **M1–M2** | IPA 解析与空间容器 | `core/ipa/` | 安全 `ZipReader`（防路径穿越/越界）、RFC 1951 裸 `Inflate`、`bplist00` + XML `Info.plist`、Apple `CgBI`（`BGRA → RGBA` + 去预乘）PNG 解码、Mach-O / FairPlay `cryptid` 校验、`SpaceStore` 多空间沙箱 |
| **M3–M4, M15–M16, M21** | Modern Xcode Mach-O / 多动态库 / `libdyld` | `core/loader/` | 64-bit Mach-O / Fat Universal 加载器、`LC_DYLD_CHAINED_FIXUPS`（arm64 + arm64e PAC 剥离）、`LC_DYLD_INFO_ONLY`、递归 `@rpath` 多动态库加载、`__mod_init_func`、`libdyld` + Wine 中继桩（`BIR_STUB_MISSING`）、可选 `dyld_shared_cache` 索引器 |
| **M5, M13, M15** | Darwin XNU 内核、`libSystem` 与 GCD | `core/kernel/` | ARM64 `svc #0x80` 系统调用分发 + Carry-flag 信号陷阱、沙箱路径重映射、`O_*`/`MAP_*`/`errno` ABI 翻译、Darwin `libSystem` ABI（`___error`、`___*_chk`、`os_unfair_lock`）、Mach IPC、支持 Apple Blocks 的 GCD |
| **M6–M7, M14, M17–M20, M26** | 语言运行时与底层系统库 | `core/objc/`, `core/swift/`, `core/kernel/` | ARM64 汇编 `_objc_msgSend` / `_objc_msgSendSuper2`、`__objc_*` small relative `method_t` 与 `__cfstring`、`libobjc` Associated Objects / Swizzling / ARC Weak Table、Apple Blocks ABI、Swift 5/6 + Concurrency + mangled `String`/集合桥接、**v1.4.0 SwiftUI→UIKit 桥接（`UIHostingController`/`_UIHostingView`）、Swift 标准库 mangled 操作与 Metadata/Witness 记录、Swift Foundation 覆盖层 + Combine 引擎、Concurrency/Dispatch/`os` 覆盖层**、`libc++abi` / `libiconv` / `libxml2` |
| **M8, M13–M14, M16, M19–M20** | Foundation、CoreData 与存储 | `core/frameworks/` | Toll-free CoreFoundation；Foundation `%@`、KVC/KVO、`NSRegularExpression`、`NSPropertyListSerialization`、`NSKeyedArchiver`/Base64/`NSURLComponents`、`NSOperationQueue`、`NSProcessInfo`、Reachability/`UIPasteboard`、HTTPS/TLS + Chunked `NSURLSession`、**CoreData SQLite ORM + `NSPredicate`**、混合 `libsqlite3` |
| **M9, M14–M17, M20–M21** | CoreGraphics、排版与 UIKit | `core/frameworks/` | `CGContext` + Paths / Gradients / `CGAffineTransform`、`CoreText`/FreeType、`CoreImage`、60Hz CoreAnimation；`UIWindow`/`UINavigationController`/`UITabBarController`/`UITableView`/`UICollectionView`/`UIScrollView`/手势、**Auto Layout + `UIStackView`**、`WKWebView` 与核心 UIKit 控件 |
| **M10, M13, M15, M17–M18, M21** | Metal → Vulkan 1.3、OpenGL ES 与音视频 | `core/frameworks/` | **实时 Metal → Vulkan 1.3 SPIR-V**（`libvulkan.so` 探测、`VkDevice`/`VkShaderModule`/`VkPipeline`/离屏 `VkRenderPass`/Staging 回读 + 软渲染回落）、OpenGL ES 2.0/3.0 / `EAGLContext`、`AVPlayer` / CoreMedia、`CoreAudio` → `AAudio` |
| **M11, M16, M19, M21** | Security、传感器与商业 Kit | `core/frameworks/` | 持久化 Keychain、FIPS-197 AES-128 / HMAC-SHA256 / `CC_SHA256` / `CC_MD5` / `libz`；`CoreMotion`/Haptics/`GameController` + Android `SensorBridge`；`LocalAuthentication`/`StoreKit`/`ATT`/`Photos`/`MapKit`/`CoreLocation`/`UserNotifications` |
| **M12, M16, M19** | Android 极薄宿主壳 | `android/` | **Material Design 3 Expressive + Monet 动态取色** APK 壳 + `RuntimeDiagnosticsSheet` + `ASurfaceControl` / `AHardwareBuffer` / `AAudio` / `SensorBridge` JNI 透传（详见 [docs/ui-design.md](docs/ui-design.md)） |

## 快速体验与下载

```bash
bir info BerryUIKitDemo.ipa
bir install BerryUIKitDemo.ipa --space default
bir run BerryUIKitDemo.ipa
```

- **v1.0.0 GA 预编译发布包**：前往 [GitHub Releases](https://github.com/miuiadmin/berry-ipa-runtime/releases) 获取 Material 3 Android ARM64 APK、示例 `BerryUIKitDemo.ipa` 与 `SHA256SUMS.txt`。
- **延伸阅读**：v1.0.0 正式版摘要见 [docs/v1.0.0-release-notes.md](docs/v1.0.0-release-notes.md)，完整六层技术设计见 [docs/architecture.md](docs/architecture.md)，界面规范见 [docs/ui-design.md](docs/ui-design.md)，源码编译见 [docs/building.md](docs/building.md)。

## 致谢

架构思路受 [Wine](https://www.winehq.org/)、[Darling](https://github.com/darlinghq/darling)、[touchHLE](https://github.com/touchHLE/touchHLE) 与 [Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf) 启发。
