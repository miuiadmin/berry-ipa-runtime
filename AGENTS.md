# Berry IPA Runtime — 工程铁律（iOS Wine）

## 技术栈定位（已定型：方案 1）
- **核心引擎（`core/`，95% 代码）**：**100% 纯原生 C++20 + ARM64 汇编 + CMake**，零 Java、零 JVM 依赖，可在 Android NDK、Linux ARM64、Docker 与 macOS 上共用同一套源码。
- **Android 宿主壳（`android/`，~5% 代码）**：仅保留系统强制要求的极薄 Activity/SurfaceView 壳与 NDK JNI 胶水，**禁止在 Kotlin/Java 层编写任何 iOS 解析或运行时逻辑**。
- **混合洁净室策略**：默认纯洁净室逐层补齐 iOS 框架（类似 Wine），同步预留用户自备 iOS IPSW / `dyld_shared_cache` 底座扩展口；仓库严禁包含任何 Apple 专有固件或 `.ipa`。

## 目录边界（Wine 模块化分层）
- `core/ipa/`：`bplist00` + XML Plist、Apple `CgBI` PNG、ARM64/ARM64e Mach-O 与 FairPlay `cryptid` 检查、`dyld_shared_cache` 校验。
- `core/loader/`：ARM64 Mach-O 64-bit / Fat 内存装载器（4K/16K 页）、`__got` / `LC_DYLD_CHAINED_FIXUPS` 绑定与 dyld 符号总路由。
- `core/kernel/`：Darwin XNU BSD 系统调用（`darwin_bsd.cc`）、Mach IPC（`mach_ipc.cc`）、Grand Central Dispatch（`dispatch.cc`）。
- `core/objc/`：ARM64 汇编 `_objc_msgSend`（`objc_msg_arm64.S`）与 Objective-C 2.0 运行时（`objc_runtime.cc`）。
- `core/frameworks/`：按框架拆分的洁净室实现——`foundation.cc`、`coregraphics.cc`、`uikit.cc`、`metal_vk.cc`（后续按需接入 Skia / FreeType / SPIRV-Cross / Swift Runtime）。
- `core/cli/`：独立命令行入口 `bir`。
- `android/`：极薄 Android APK 壳 + `android/jni/bir_android_jni.cc`（通过 `externalNativeBuild` 直接复用根 `CMakeLists.txt`）。
