# Berry IPA Runtime — 工程铁律

## 定位与目标
- **产品形态**：面向 arm64 Android 12–16 的 **iOS `.ipa` 应用虚拟空间 APK**（`com.berry.ipa.runtime`，无 Root、无虚拟机）。
- **核心策略（混合洁净室）**：
  1. 默认通过**纯洁净室用户态 ARM64 运行时**逐层拆补 iOS 执行栈（Mach-O/dyld 加载器 → Darwin XNU BSD + Mach IPC 翻译层 → Objective-C 2.0 / CoreFoundation / Foundation / CoreGraphics / QuartzCore / UIKit / Metal→Vulkan / CoreAudio→AAudio）；
  2. 同步预留可选的用户自备 iOS IPSW / `dyld_shared_cache` 底座导入通道，仓库**严禁**提交任何 Apple 专有固件、密钥、签名或 `.ipa` 文件。

## 模块边界
- `shared/`：纯 Kotlin 领域层（`ZipReader`、`PlistParser` 二进制+XML、`CgBiPngDecoder`、`MachOParser`、`IpaParser`、`SpaceStore`、`IpswBaseImporter`），无 Android SDK 依赖，必须可在 JVM 下独立跑通 `:shared:test`。
- `runtime/`：ARM64 C++20/汇编用户态运行时 `bir`（Mach-O 64 位加载器 + dyld 符号绑定 + Darwin/Mach 系统调用与 IPC + 洁净室 ObjC/Foundation/UIKit 框架桩），打进 APK 为 `libbir_exec.so`。
- `protocol/`：宿主与运行时共享的唯一 ABI 头文件 `disp.h`（12 层合成、Audio Ring、焦点退回）。
- `native/`：Android NDK 28.2 JNI 桥 `libbir_native.so`（`-static-libstdc++`、16 KB 页对齐、12 层原子 `ASurfaceControl` + `AAudio` + 非阻塞 `/dev/input` 触摸/手势管道）。
- `app/`：Material 3 Compose 虚拟空间桌面与全屏会话宿主。

## 验证底线
- 每次改动必须通过：`./gradlew :shared:test`、`bash tests/run-m1-docker.sh`（原生 arm64 Linux 下真 Mach-O 执行）与 `bash build.sh`（全栈编译 + arm64 APK 组装）。
- 仅报告真实执行并通过的结果；未经用户明确要求不执行 git commit/push。
