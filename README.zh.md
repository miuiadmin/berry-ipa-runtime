<p align="center">
  <img src="docs/header.svg" alt="Berry IPA Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-ipa-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  面向 arm64 Android 手机的 iPhone <code>.ipa</code> 应用虚拟空间：无需 Root，也不使用虚拟机，通过逐层拆解并洁净室补全 iOS 用户态运行栈，在 Android 原生 ARM64 CPU 上加载与运行已脱壳的 64 位 <code>.ipa</code> 应用。
</p>

<p align="center">
  <a href="#开始使用">开始使用</a> ·
  <a href="#分层架构">分层架构</a> ·
  <a href="docs/architecture.md">架构设计</a> ·
  <a href="docs/building.md">编译指南</a> ·
  <a href="README.md">English</a>
</p>

---

## 核心思路

iOS 并不开源，因此 **Berry IPA Runtime** 不走笨重的虚拟机路线，而是采用**「混合洁净室逐层拆补」**策略：

1. **ARM64 指令集同构直跑**：现代 Android 手机与 iPhone 同属 ARM64，机器码无需指令集翻译；
2. **默认纯洁净室运行栈**：自研 ARM64 Mach-O/dyld 加载器 → Darwin BSD + Mach IPC 翻译层 → 汇编级 `objc_msgSend` Objective-C 2.0 运行时 → 模块化 `CoreFoundation` / `Foundation` / `CoreGraphics` / `QuartzCore` / `UIKit` / `Metal → Vulkan` / `CoreAudio → AAudio` 洁净室实现，开箱不依赖任何 Apple 固件；
3. **可选 iOS 系统底座通道**：面向复杂商业 `.ipa`，预留导入用户自备解密 iOS IPSW / `dyld_shared_cache` 的可选入口。本仓库**不包含**任何 Apple 专有代码、二进制或固件。

## 分层架构

| 层级 | 目录 | 核心职责 |
|---|---|---|
| 虚拟空间桌面 APK | `app/` | Material 3 Compose 桌面、多开克隆空间、`.ipa` 导入、全屏 `AppSessionActivity` |
| 纯 Kotlin 领域层 | `shared/` | 安全 ZIP、二进制(`bplist00`)与 XML `Info.plist`、Apple `CgBI` PNG 转标准 RGBA、Mach-O 64/Fat 与 FairPlay `cryptid` 探测、iOS 沙箱容器管理、IPSW/`dyld_shared_cache` 导入器 |
| ARM64 用户态运行时 | `runtime/` | `bir`（`libbir_exec.so`）：Mach-O 64 位加载器（动态 4K/16K 页）、dyld 符号绑定、Darwin/Mach 系统调用、ARM64 `objc_msgSend` + ObjC 2.0 + Foundation + UIKit/CG 洁净室框架 |
| 宿主协议 | `protocol/` | 唯一 ABI 头文件 `disp.h`（显示、音频、焦点退回） |
| Android NDK 桥接 | `native/` | `libbir_native.so`：12 层原子 `ASurfaceControl` + `AHardwareBuffer`、`AAudio` 共享环、非阻塞触摸与手势管道 |

## 开始使用

```bash
# 1. 运行纯 Kotlin 领域层单测（bplist00、CgBI PNG、Mach-O、IPA、SpaceStore）
./gradlew :shared:test

# 2. 在 arm64 Docker 非特权沙箱中实跑真实 ARM64 Mach-O 二进制集成测试
bash tests/run-m1-docker.sh

# 3. 一键编译运行时 + Android NDK JNI + arm64 Debug APK
bash build.sh
# 产物：build/berry-ipa-runtime-debug.apk
```

详细构建与设计文档见 [docs/building.md](docs/building.md) 与 [docs/architecture.md](docs/architecture.md)。

## 致谢

架构设计受开源 Darwin/iOS 兼容研究项目 [Darling](https://github.com/darlinghq/darling)、[touchHLE](https://github.com/touchHLE/touchHLE)、[Cycada/Cider](https://www.cs.columbia.edu/~nieh/pubs/asplos2014_cider.pdf) 启发，并与姊妹项目 [berry-hap-runtime](https://github.com/miuiadmin/berry-hap-runtime) 共享虚拟空间工程范式。
